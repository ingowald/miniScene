// ======================================================================== //
// Copyright 2018-2026 Ingo Wald                                            //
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

#pragma once

#include "miniScene/Scene.h"
#include <map>

namespace mini {
  namespace vtp {

    /*! a list of scalars that VTP files allow to specify for each
      triangle mesh. Only single-component arrays are considered. */
    struct ScalarFields {
      typedef std::shared_ptr<ScalarFields> SP;

      /*! point-data arrays; one value per mesh vertex */
      std::map<std::string/*name*/,
               std::vector<float>/*values*/> perVertex;
      /*! cell-data arrays; one value per mesh triangle (polygons that
          got triangulated replicate their value for every triangle) */
      std::map<std::string/*name*/,
               std::vector<float>/*values*/> perTriangle;
    };
  }

  /*! loads a VTK XML polydata (.vtp) file */
  Scene::SP loadVTP(/*! name of file to be read */
                    const std::string &vtpFileName,
                    /*! if not null we will use the provided std::map
                      to store all scalar fields we encountered while
                      loading */
                    std::map<Mesh::SP,vtp::ScalarFields::SP> *foundScalarFields=nullptr);
}
