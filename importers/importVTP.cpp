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

#include "importVTP.h"

#include <vtkCellArray.h>
#include <vtkCellData.h>
#include <vtkDataArray.h>
#include <vtkIdList.h>
#include <vtkNew.h>
#include <vtkPointData.h>
#include <vtkPoints.h>
#include <vtkPolyData.h>
#include <vtkXMLPolyDataReader.h>

namespace mini {

  /*! loads a VTK XML polydata (.vtp) file; all polygons and triangle
      strips get triangulated into a single mesh (vertices, lines,
      and other non-surface cells are ignored) */
  Scene::SP loadVTP(const std::string &fileName,
                    std::map<Mesh::SP,vtp::ScalarFields::SP> *foundScalarFields)
  {
    vtkNew<vtkXMLPolyDataReader> reader;
    if (!reader->CanReadFile(fileName.c_str()))
      throw std::runtime_error("could not open '"+fileName
                               +"' as a VTK XML polydata (.vtp) file");
    reader->SetFileName(fileName.c_str());
    reader->Update();
    if (reader->GetErrorCode() != 0)
      throw std::runtime_error("error reading vtp file '"+fileName+"'");

    vtkPolyData *poly = reader->GetOutput();
    if (!poly || !poly->GetPoints())
      throw std::runtime_error("vtp file '"+fileName+"' does not contain any points");

    Mesh::SP mesh = Mesh::create();

    // ------------------------------------------------------------------
    // vertices
    // ------------------------------------------------------------------
    const vtkIdType numPoints = poly->GetNumberOfPoints();
    mesh->vertices.resize(numPoints);
    for (vtkIdType i=0;i<numPoints;i++) {
      double p[3];
      poly->GetPoint(i,p);
      mesh->vertices[i] = vec3f((float)p[0],(float)p[1],(float)p[2]);
    }

    vtkPointData *pointData = poly->GetPointData();
    vtkCellData  *cellData  = poly->GetCellData();

    // vertex normals, if present
    if (vtkDataArray *normals = pointData->GetNormals()) {
      if (normals->GetNumberOfComponents() == 3
          && normals->GetNumberOfTuples() == numPoints) {
        mesh->normals.resize(numPoints);
        for (vtkIdType i=0;i<numPoints;i++) {
          double n[3];
          normals->GetTuple(i,n);
          mesh->normals[i] = vec3f((float)n[0],(float)n[1],(float)n[2]);
        }
      }
    }

    // texture coordinates, if present
    if (vtkDataArray *tcoords = pointData->GetTCoords()) {
      if (tcoords->GetNumberOfComponents() >= 2
          && tcoords->GetNumberOfTuples() == numPoints) {
        mesh->texcoords.resize(numPoints);
        for (vtkIdType i=0;i<numPoints;i++)
          mesh->texcoords[i] = vec2f((float)tcoords->GetComponent(i,0),
                                     (float)tcoords->GetComponent(i,1));
      }
    }

    // ------------------------------------------------------------------
    // triangles. we remember, for every triangle, the vtk cell it
    // came from, so we can later map cell data to triangles. Note that
    // vtkPolyData's cell IDs are ordered verts, lines, polys, strips.
    // ------------------------------------------------------------------
    std::vector<vtkIdType> triCellID;
    const vtkIdType numVerts = poly->GetNumberOfVerts();
    const vtkIdType numLines = poly->GetNumberOfLines();
    const vtkIdType numPolys = poly->GetNumberOfPolys();

    auto addTri = [&](vtkIdType a, vtkIdType b, vtkIdType c, vtkIdType cellID) {
      if (a == b || b == c || a == c) return; // degenerate
      mesh->indices.push_back(vec3i((int)a,(int)b,(int)c));
      triCellID.push_back(cellID);
    };

    vtkNew<vtkIdList> ids;
    if (vtkCellArray *polys = poly->GetPolys()) {
      vtkIdType cellID = numVerts+numLines;
      for (vtkIdType i=0;i<polys->GetNumberOfCells();i++,cellID++) {
        polys->GetCellAtId(i,ids);
        // fan-triangulate (assumes convex polygons, which is what
        // vtk producers typically write)
        for (vtkIdType j=2;j<ids->GetNumberOfIds();j++)
          addTri(ids->GetId(0),ids->GetId(j-1),ids->GetId(j),cellID);
      }
    }
    if (vtkCellArray *strips = poly->GetStrips()) {
      vtkIdType cellID = numVerts+numLines+numPolys;
      for (vtkIdType i=0;i<strips->GetNumberOfCells();i++,cellID++) {
        strips->GetCellAtId(i,ids);
        for (vtkIdType j=2;j<ids->GetNumberOfIds();j++) {
          // flip every other triangle to keep consistent orientation
          if (j & 1)
            addTri(ids->GetId(j-1),ids->GetId(j-2),ids->GetId(j),cellID);
          else
            addTri(ids->GetId(j-2),ids->GetId(j-1),ids->GetId(j),cellID);
        }
      }
    }

    if (mesh->indices.empty())
      throw std::runtime_error("vtp file '"+fileName
                               +"' does not contain any polygons or triangle strips");

    // ------------------------------------------------------------------
    // scalar fields
    // ------------------------------------------------------------------
    if (foundScalarFields) {
      vtp::ScalarFields::SP fields = std::make_shared<vtp::ScalarFields>();
      for (int a=0;a<pointData->GetNumberOfArrays();a++) {
        vtkDataArray *array = pointData->GetArray(a);
        if (!array || !array->GetName()
            || array->GetNumberOfComponents() != 1
            || array->GetNumberOfTuples() != numPoints) continue;
        std::vector<float> &values = fields->perVertex[array->GetName()];
        values.resize(numPoints);
        for (vtkIdType i=0;i<numPoints;i++)
          values[i] = (float)array->GetComponent(i,0);
      }
      const vtkIdType numCells = poly->GetNumberOfCells();
      for (int a=0;a<cellData->GetNumberOfArrays();a++) {
        vtkDataArray *array = cellData->GetArray(a);
        if (!array || !array->GetName()
            || array->GetNumberOfComponents() != 1
            || array->GetNumberOfTuples() != numCells) continue;
        std::vector<float> &values = fields->perTriangle[array->GetName()];
        values.resize(triCellID.size());
        for (size_t i=0;i<triCellID.size();i++)
          values[i] = (float)array->GetComponent(triCellID[i],0);
      }
      (*foundScalarFields)[mesh] = fields;
    }

    Object::SP object = Object::create({mesh});
    Instance::SP inst = Instance::create(object);
    return Scene::create({inst});
  }

} // ::mini
