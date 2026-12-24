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
#pragma once

// Geometry of a Wavefront OBJ (the file FoundationPose reads): `v` positions and
// `f` polygons (fan-triangulated; `i`, `i/t`, `i//n`, `i/t/n`, negative = relative).
// Everything else (textures, normals, groups, materials) is ignored.
// Configuration-time only.

#include <array>
#include <cstdint>
#include <istream>
#include <string>
#include <vector>

namespace manyforge::perception::verification
{

struct TriangleMesh
{
  std::vector<float> vertices;           // x, y, z per vertex, metres
  std::vector<std::uint32_t> triangles;  // three vertex indices per triangle
  std::array<float, 3> minimum{}, maximum{};
};

enum class ObjError : std::uint8_t { None, Unreadable, Malformed, Empty };

struct ObjResult
{
  TriangleMesh mesh;
  ObjError error{ObjError::None};
};

ObjResult ReadObj(std::istream & input);
ObjResult ReadObjFile(const std::string & path);

}  // namespace manyforge::perception::verification
