// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "manyforge_perception_provider/verification/obj_mesh.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace manyforge::perception::verification
{
namespace
{

// The vertex index of one face token ("i", "i/t", "i//n", "i/t/n"), 0-based.
bool VertexIndex(const std::string & token, std::size_t vertex_count, std::uint32_t & index)
{
  const auto end = token.find('/');
  const std::string text = token.substr(0, end);
  if (text.empty()) {return false;}
  char * stop = nullptr;
  const long value = std::strtol(text.c_str(), &stop, 10);
  if (*stop != '\0' || value == 0) {return false;}
  const long resolved = value > 0 ? value - 1 : static_cast<long>(vertex_count) + value;
  if (resolved < 0 || static_cast<std::size_t>(resolved) >= vertex_count) {return false;}
  index = static_cast<std::uint32_t>(resolved);
  return true;
}

}  // namespace

ObjResult ReadObj(std::istream & input)
{
  ObjResult result;
  auto & mesh = result.mesh;
  std::string line;
  std::vector<std::uint32_t> polygon;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string kind;
    fields >> kind;
    if (kind == "v") {
      float x{}, y{}, z{};
      if (!(fields >> x >> y >> z)) {result.error = ObjError::Malformed; return result;}
      mesh.vertices.insert(mesh.vertices.end(), {x, y, z});
    } else if (kind == "f") {
      polygon.clear();
      std::string token;
      const std::size_t vertex_count = mesh.vertices.size() / 3;
      while (fields >> token) {
        std::uint32_t index{};
        if (!VertexIndex(token, vertex_count, index)) {
          result.error = ObjError::Malformed;
          return result;
        }
        polygon.push_back(index);
      }
      if (polygon.size() < 3) {result.error = ObjError::Malformed; return result;}
      for (std::size_t k = 1; k + 1 < polygon.size(); ++k) {
        mesh.triangles.insert(mesh.triangles.end(), {polygon[0], polygon[k], polygon[k + 1]});
      }
    }
  }
  if (input.bad()) {result.error = ObjError::Unreadable; return result;}
  if (mesh.triangles.empty()) {result.error = ObjError::Empty; return result;}
  for (int axis = 0; axis < 3; ++axis) {
    mesh.minimum[axis] = mesh.maximum[axis] = mesh.vertices[axis];
  }
  for (std::size_t i = 0; i < mesh.vertices.size(); i += 3) {
    for (int axis = 0; axis < 3; ++axis) {
      mesh.minimum[axis] = std::min(mesh.minimum[axis], mesh.vertices[i + axis]);
      mesh.maximum[axis] = std::max(mesh.maximum[axis], mesh.vertices[i + axis]);
    }
  }
  return result;
}

ObjResult ReadObjFile(const std::string & path)
{
  std::ifstream file(path);
  if (!file) {
    ObjResult result;
    result.error = ObjError::Unreadable;
    return result;
  }
  return ReadObj(file);
}

}  // namespace manyforge::perception::verification
