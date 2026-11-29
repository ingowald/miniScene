// ======================================================================== //
// Copyright 2018-2024 Ingo Wald                                            //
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

#include "miniScene/Scene.h"
#include <cstring>
#include <set>

#define TINYOBJLOADER_IMPLEMENTATION
#include "tiny_obj_loader.h"

#define STB_IMAGE_IMPLEMENTATION 1
#include "stb/stb_image.h"

namespace mini {

  struct index_less {
    inline bool operator()(const tinyobj::index_t &a,
                           const tinyobj::index_t &b) const
    {
      if (a.vertex_index < b.vertex_index) return true;
      if (a.vertex_index > b.vertex_index) return false;
    
      if (a.normal_index < b.normal_index) return true;
      if (a.normal_index > b.normal_index) return false;
    
      if (a.texcoord_index < b.texcoord_index) return true;
      if (a.texcoord_index > b.texcoord_index) return false;
    
      return false;
    }
  };

  /*! find vertex with given position, normal, texcoord, and return
    its vertex ID, or, if it doesn't exit, add it to the mesh, and
    its just-created index */
  int addVertex(Mesh::SP mesh,
                tinyobj::attrib_t &attributes,
                const tinyobj::index_t &idx,
                std::map<tinyobj::index_t,int,index_less> &knownVertices)
  {
    if (knownVertices.find(idx) != knownVertices.end())
      return knownVertices[idx];

    const vec3f *vertex_array   = (const vec3f*)attributes.vertices.data();
    const vec3f *normal_array   = (const vec3f*)attributes.normals.data();
    const vec2f *texcoord_array = (const vec2f*)attributes.texcoords.data();
    
    int newID = (int)mesh->vertices.size();
    knownVertices[idx] = newID;

    mesh->vertices.push_back(vertex_array[idx.vertex_index]);
    if (idx.normal_index >= 0) {
      while (mesh->normals.size() < mesh->vertices.size())
        mesh->normals.push_back(normal_array[idx.normal_index]);
    }
    if (idx.texcoord_index >= 0) {
      while (mesh->texcoords.size() < mesh->vertices.size())
        mesh->texcoords.push_back(texcoord_array[idx.texcoord_index]);
    }
    
    return newID;
  }



  Texture::SP doLoadTexture(const std::string &fileName)
  {
    Texture::SP texture;
    vec2i res;
    int   comp;
    unsigned char* image = stbi_load(fileName.c_str(),
                                     &res.x, &res.y, &comp, STBI_rgb_alpha);
    // int textureID = -1;
    if (image) {
      for (int y=0;y<res.y/2;y++) {
        uint32_t *line_y = ((uint32_t*)image) + y * res.x;
        uint32_t *mirrored_y = ((uint32_t*)image) + (res.y-1-y) * res.x;
        for (int x=0;x<res.x;x++) {
          std::swap(line_y[x],mirrored_y[x]);
        }
      }

      texture = std::make_shared<Texture>();
      texture->size = res;
      texture->data.resize(res.x*res.y*sizeof(int));
      texture->format = Texture::RGBA_UINT8;
      memcpy(texture->data.data(),image,texture->data.size());

      /* iw - actually, it seems that stbi loads the pictures
         mirrored along the y axis - mirror them here */
      
      STBI_FREE(image);
    }

    return texture;
  }

  /*! load a texture (if not already loaded), and return its ID in the
    model's textures[] vector. Textures that could not get loaded
    return -1 */
  Texture::SP loadTexture(std::map<std::string,Texture::SP> &knownTextures,
                          const std::string &inFileName,
                          const std::string &modelPath)
  {
    if (inFileName == "")
      return nullptr;
    
    if (knownTextures.find(inFileName) != knownTextures.end())
      return knownTextures[inFileName];

    std::string fileName = inFileName;
    // first, fix backspaces:
    for (auto &c : fileName)
      if (c == '\\') c = '/';

    Texture::SP texture = doLoadTexture(modelPath+"/"+fileName);

    // for our windows users, try the usual 'all upper' and 'all
    // lower' variants as well, in case users use one spelling in
    // material file while file system uses the other ...
    // if (!texture)
    //   texture = doLoadTexture(modelPath+"/"+to_upper(fileName));
    // if (!texture)
    //   texture = doLoadTexture(modelPath+"/"+to_lower(fileName));
    // if (!texture)
    //   // for casual effects sponza model ....
    //   texture = doLoadTexture(modelPath+"/"+to_lower_not_ext(fileName));

    if (!texture) {
      std::cout << MINI_TERMINAL_RED
                << "Could not load texture from " << modelPath+"/"+fileName << "!"
                << MINI_TERMINAL_DEFAULT << std::endl;
    }
      
    knownTextures[inFileName] = texture;
    return texture;
  }
  
  inline vec3f toVec3f(const tinyobj::real_t v[3])
  { return vec3f(float(v[0]),float(v[1]),float(v[2])); }

  inline float maxComponent(const vec3f &v)
  { return std::max(v.x,std::max(v.y,v.z)); }

  /*! converts a blinn-phong specular exponent (mtl 'Ns') to a
      perceptual (ie, "sqrt(alpha)") roughness in [0,1], using the
      usual n = 2/alpha^2-2 equivalence */
  inline float roughnessFromShininess(float Ns)
  {
    Ns = std::max(0.f,Ns);
    return std::min(1.f,powf(2.f/(Ns+2.f),.25f));
  }

  /*! creates an ANARI ('physicallyBased') material from the given
      obj/mtl material. If the mtl file uses the PBR extension
      (Pr/Pm/Ps/Pc/Pcr, map_Pr/map_Pm/norm) those values get used
      directly; otherwise we derive the PBR parameters from the
      classic phong-style values (Kd/Ks/Ns/d/Tf/illum) */
  ANARIMaterial::SP createMaterial(const tinyobj::material_t &objMat,
                                   std::map<std::string,Texture::SP> &knownTextures,
                                   const std::string &modelDir)
  {
    ANARIMaterial::SP mat = ANARIMaterial::create();
    auto tex = [&](const std::string &name)
    { return loadTexture(knownTextures,name,modelDir); };

    const vec3f Kd = toVec3f(objMat.diffuse);
    const vec3f Ks = toVec3f(objMat.specular);
    const vec3f Tf = toVec3f(objMat.transmittance);
    const float maxKs = maxComponent(Ks);
    const float maxTf = maxComponent(Tf);

    const bool isPBR
      =  objMat.roughness > 0.f
      || objMat.metallic > 0.f
      || objMat.sheen > 0.f
      || objMat.clearcoat_thickness > 0.f
      || objMat.clearcoat_roughness > 0.f
      || !objMat.roughness_texname.empty()
      || !objMat.metallic_texname.empty()
      || !objMat.sheen_texname.empty();

    // illum 4,6,7,9 are the 'glass' illumination models; otherwise a
    // non-zero Tf with d<1 indicates transmission
    const int  illum   = objMat.illum;
    const bool isGlass
      =  illum == 4 || illum == 6 || illum == 7 || illum == 9
      || (maxTf > 0.f && objMat.dissolve < 1.f);

    mat->baseColor         = Kd;
    mat->baseColor_texture = tex(objMat.diffuse_texname);
    // miniScene's defaults for these differ from ANARI's (1,1,1)
    mat->specular          = 1.f;
    mat->specularColor     = vec3f(1.f);

    // ------------------------------------------------------------------
    // metal / roughness / specular
    // ------------------------------------------------------------------
    if (isGlass) {
      // glass in phong-style mtls usually has Kd=0; the 'color' of
      // glass is its transmission filter, so use that as base color
      // (which is what tints transmission in the ANARI model)
      mat->metallic  = isPBR ? float(objMat.metallic) : 0.f;
      mat->roughness = isPBR ? float(objMat.roughness) : 0.f;
      mat->roughness_texture = tex(objMat.roughness_texname);
      if (maxComponent(Kd) < 1e-3f && !mat->baseColor_texture)
        mat->baseColor = maxTf > 0.f ? Tf*(1.f/maxTf) : vec3f(1.f);
    } else if (isPBR) {
      mat->metallic          = float(objMat.metallic);
      mat->metallic_texture  = tex(objMat.metallic_texname);
      mat->roughness         = float(objMat.roughness);
      mat->roughness_texture = tex(objMat.roughness_texname);
    } else {
      mat->roughness = roughnessFromShininess(float(objMat.shininess));
      if (maxComponent(Kd) < 1e-3f && maxKs > 0.f
          && mat->baseColor_texture == nullptr) {
        // no diffuse, only specular: that's how phong-style mtl
        // files usually describe metals (and mirrors)
        mat->metallic  = 1.f;
        mat->baseColor = Ks;
        mat->baseColor_texture = tex(objMat.specular_texname);
      } else {
        // dielectric; Ks controls strength and tint of the specular
        // layer
        mat->metallic      = 0.f;
        mat->specular      = std::min(1.f,maxKs);
        mat->specularColor = maxKs > 0.f ? Ks*(1.f/maxKs) : vec3f(1.f);
        mat->specular_texture = tex(objMat.specular_texname);
      }
    }

    // ------------------------------------------------------------------
    // other PBR layers
    // ------------------------------------------------------------------
    mat->clearcoat          = float(objMat.clearcoat_thickness);
    mat->clearcoatRoughness = float(objMat.clearcoat_roughness);
    mat->sheenColor         = vec3f(float(objMat.sheen));
    mat->sheenColor_texture = tex(objMat.sheen_texname);
    mat->normal_texture     = tex(objMat.normal_texname);

    // ------------------------------------------------------------------
    // emission
    // ------------------------------------------------------------------
    mat->emissive         = toVec3f(objMat.emission);
    mat->emissive_texture = tex(objMat.emissive_texname);
    if (mat->emissive_texture && maxComponent(mat->emissive) == 0.f)
      mat->emissive = vec3f(1.f);

    // ------------------------------------------------------------------
    // transmission and refraction
    // ------------------------------------------------------------------
    // tinyobj's default for 'Ni' is 1.0, which is never what we want
    mat->ior = objMat.ior > 1.f ? float(objMat.ior) : 1.5f;
    if (isGlass) {
      mat->transmission = (maxTf > 0.f) ? std::min(1.f,maxTf) : 1.f;
      mat->opacity   = 1.f;
      mat->alphaMode = ANARIMaterial::AM_OPAQUE;
    } else {
      // ------------------------------------------------------------------
      // plain (non-refractive) transparency / cut-outs
      // ------------------------------------------------------------------
      mat->opacity         = float(objMat.dissolve);
      mat->opacity_texture = tex(objMat.alpha_texname);
      if (mat->opacity_texture)
        mat->alphaMode = ANARIMaterial::AM_MASK;
      else if (mat->opacity < 1.f)
        mat->alphaMode = ANARIMaterial::AM_BLEND;
      else
        mat->alphaMode = ANARIMaterial::AM_OPAQUE;
    }
    return mat;
  }

  Scene::SP loadOBJ(const std::string &objFile)
  {
    Scene::SP scene = std::make_shared<Scene>();
    Object::SP model = std::make_shared<Object>();
    scene->instances.push_back(std::make_shared<Instance>(model));
#if 0
    // hard-coded v-and-f-only obj files - no materials, no textures,
    // no nothing, but properly handling general polygons.
    std::string line;
    std::ifstream in(objFile.c_str());
    Mesh::SP mesh;
    std::map<int,int> knownVertices;
    std::vector<vec3f> vertices;
    while (in) {
      std::getline(in,line);
      if (!in.good()) break;
      if (line[0] == 'v' && line[1] == ' ') {
        vec3f v;
        sscanf((char*)line.c_str(),"v %f %f %f",&v.x,&v.y,&v.z);
        vertices.push_back(v);
      } else if (line[0] == '#' && line[1] == ' ') {
        continue;
      } else if (line[0] == 'g' && line[1] == ' ') {
        mesh = Mesh::create();
        model->meshes.push_back(mesh);
        knownVertices.clear();
      } else if (line[0] == 'f' && line[1] == ' ') {
        char *s = strtok((char*)line.c_str()," \n\t");
        std::vector<int> face;
        while (true) {
          s = strtok(nullptr," \n\t");
          if (!s) break;
          face.push_back(std::stoi(s));
        }
        for (auto &i : face) {
          if (knownVertices.find(i) == knownVertices.end()) {
            knownVertices[i] = mesh->vertices.size();
            mesh->vertices.push_back(vertices[i-1]);
          } 
          i = knownVertices[i];
        }
        for (int i=2;i<face.size();i++)
          mesh->indices.push_back({face[0],face[i-1],face[i]});
      } else
        throw std::runtime_error("not simple obj input format: "+line);
    }
    return scene;
#endif
    const std::string modelDir
      = objFile.substr(0,objFile.rfind('/')+1);
    
    tinyobj::attrib_t attributes;
    std::vector<tinyobj::shape_t> shapes;
    std::vector<tinyobj::material_t> materials;
    std::string err = "";

    std::cout << "reading OBJ file '" << objFile << " from directory '" << modelDir << "'" << std::endl;
    bool readOK
      = tinyobj::LoadObj(&attributes,
                         &shapes,
                         &materials,
                         &err,
                         &err,
                         objFile.c_str(),
                         modelDir.c_str(),
                         /* triangulate */true);
    if (!readOK) {
      throw std::runtime_error("Could not read OBJ model from "+objFile+" : "+err);
    }

    if (materials.empty())
      std::cout << MINI_TERMINAL_RED
                << "WARNING: NO MATERIALS (could not find/parse mtl file!?)"
                << MINI_TERMINAL_DEFAULT << std::endl;

    std::map<std::string,Texture::SP> knownTextures;

    ANARIMaterial::SP dummyMaterial = ANARIMaterial::create();
    dummyMaterial->baseColor = randomColor(size_t(dummyMaterial.get()));
    dummyMaterial->metallic  = 0.f;
    dummyMaterial->roughness = .5f;
    dummyMaterial->alphaMode = ANARIMaterial::AM_OPAQUE;

    std::vector<ANARIMaterial::SP> objMaterials;
    for (auto &objMat : materials) {
      ANARIMaterial::SP material = createMaterial(objMat,knownTextures,modelDir);
      objMaterials.push_back(material);

      if (objMat.name == "default")  {
        std::cout << "found material with name 'default' - will be using"
                  << " that for any material that cannot be otherwise resolved..."
                  << std::endl;
        dummyMaterial = material;
      }
    }

    std::cout << "Done loading obj file - found "
              << shapes.size() << " shapes with "
              << materials.size() << " materials" << std::endl;

    for (int shapeID=0;shapeID<(int)shapes.size();shapeID++) {
      tinyobj::shape_t &shape = shapes[shapeID];

      Mesh::SP mesh = std::make_shared<Mesh>();
        
      std::set<int> materialIDs;
      for (auto faceMatID : shape.mesh.material_ids)
        materialIDs.insert(faceMatID);
      
      
      for (int materialID : materialIDs) {
        std::map<tinyobj::index_t,int,index_less> knownVertices;
        Mesh::SP mesh = std::make_shared<Mesh>();
          
        for (size_t faceID=0;faceID<shape.mesh.material_ids.size();faceID++) {
          if (shape.mesh.material_ids[faceID] != materialID) continue;
          if (shape.mesh.num_face_vertices[faceID] != 3)
            throw std::runtime_error("not properly tessellated");
          tinyobj::index_t idx0 = shape.mesh.indices[3*faceID+0];
          tinyobj::index_t idx1 = shape.mesh.indices[3*faceID+1];
          tinyobj::index_t idx2 = shape.mesh.indices[3*faceID+2];
          
          vec3i idx(addVertex(mesh, attributes, idx0, knownVertices),
                    addVertex(mesh, attributes, idx1, knownVertices),
                    addVertex(mesh, attributes, idx2, knownVertices));
          mesh->indices.push_back(idx);
        }
        if (materialID >= 0 && materialID < (int)objMaterials.size())
          mesh->material = objMaterials[materialID];
        else
          mesh->material = dummyMaterial;
          
        if (mesh->vertices.empty())
          /* ignore this mesh */;
        else {
          model->meshes.push_back(mesh);
        }
      }
    }

    return scene;
  }

} // ::mini


