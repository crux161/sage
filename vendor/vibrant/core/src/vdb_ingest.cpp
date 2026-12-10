// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#ifdef VIBRANT_HAVE_OPENVDB

#include "vibrant/core/vdb_ingest.hpp"

#include <cmath>
#include <stdexcept>

#include <openvdb/openvdb.h>
#include <nanovdb/NanoVDB.h>
#include <nanovdb/tools/CreateNanoGrid.h>

namespace vibrant::core {
namespace {

NanoVDBBuffer toFp16Handle(const openvdb::FloatGrid& grid) {
  auto handle = nanovdb::tools::createNanoGrid<openvdb::FloatGrid, nanovdb::Fp16>(grid);
  NanoVDBBuffer b;
  const auto& buf = handle.buffer();
  const auto* p = reinterpret_cast<const uint8_t*>(buf.data());
  b.data.assign(p, p + buf.size());
  return b;
}

}  // namespace

NanoVDBBuffer ingestVdbToFp16NanoVDB(const std::string& path) {
  openvdb::initialize();
  openvdb::io::File file(path);
  file.open();
  openvdb::GridBase::Ptr base;
  for (auto it = file.beginName(); it != file.endName(); ++it) {
    auto g = file.readGrid(*it);
    if (g && g->isType<openvdb::FloatGrid>()) { base = g; break; }
  }
  file.close();
  if (!base) throw std::runtime_error("no FloatGrid found in " + path);
  auto grid = openvdb::gridPtrCast<openvdb::FloatGrid>(base);
  auto b = toFp16Handle(*grid);
  b.dim = 0;  // domain derived from grid transform at layout time (Phase 1b)
  return b;
}

NanoVDBBuffer makeSyntheticFp16NanoVDB(int dim) {
  openvdb::initialize();
  auto grid = openvdb::FloatGrid::create(0.0f);
  grid->setName("density");
  const float c = dim * 0.5f, r = dim * 0.3f;
  auto& tree = grid->tree();
  for (int z = 0; z < dim; ++z)
    for (int y = 0; y < dim; ++y)
      for (int x = 0; x < dim; ++x) {
        const float dx = x - c, dy = y - c, dz = z - c;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d < r) tree.setValue(openvdb::Coord(x, y, z), 1.0f - d / r);
      }
  auto b = toFp16Handle(*grid);
  b.dim = dim;
  return b;
}

}  // namespace vibrant::core

#endif  // VIBRANT_HAVE_OPENVDB
