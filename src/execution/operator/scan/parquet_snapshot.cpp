//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// parquet_snapshot.cpp
//
// Identification: src/execution/operator/scan/parquet_snapshot.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/scan/parquet_snapshot.h"

#include <filesystem>
#include <utility>

#include "common/exception.h"
#include "execution/operator/resolve_table_storage.h"
#include "fmt/format.h"
#include "storage/parquet/external_schema.h"
#include "storage/parquet/parquet_manifest.h"
#include "storage/table/parquet_table.h"

namespace bumblebee {

/** @brief Open every file `manifest` lists, checking each against the catalog schema. */
static auto OpenFiles(const ParquetTable &table, const ParquetManifest &manifest, const std::string &table_name)
    -> std::shared_ptr<ParquetSnapshot> {
  auto snapshot = std::make_shared<ParquetSnapshot>();
  snapshot->readers_.reserve(manifest.entries_.size());
  for (const auto &entry : manifest.entries_) {
    auto file_path = (std::filesystem::path(table.GetPath()) / entry.file_name_).string();
    auto reader = std::make_unique<ParquetReader>(GlobalParquetAllocator(), file_path, table.GetSchema()->GetTypes());
    // Guard against externally replaced files: the footer must still match the catalog schema.
    if (!ExternalSchemaMatches(*table.GetSchema(), reader->names_, reader->return_types_)) {
      throw ExecutionException(fmt::format("external table '{}': parquet file '{}' no longer matches the table schema",
                                           table_name, entry.file_name_));
    }
    snapshot->readers_.push_back(std::move(reader));
  }
  return snapshot;
}

auto ParquetSnapshot::Open(ClientContext &context, table_oid_t table_oid, const std::string &table_name)
    -> std::shared_ptr<ParquetSnapshot> {
  const auto *parquet =
      ResolveTableStorage<ParquetTable>(context, table_oid, "ParquetScan", "an external parquet table");
  const auto &dir = parquet->GetPath();
  auto manifest = ParquetManifestIO::ReadLatest(dir);
  while (manifest.has_value()) {
    try {
      return OpenFiles(*parquet, *manifest, table_name);
    } catch (const Exception &) {
      // A writer that committed since the manifest was read has already unlinked the files it
      // replaced. Only then is a newer manifest there to retry with; anything else is a real error.
      auto newer = ParquetManifestIO::ReadLatest(dir);
      if (!newer.has_value() || newer->version_ == manifest->version_) {
        throw;
      }
      manifest = std::move(newer);
    }
  }
  throw ExecutionException(
      fmt::format("external table '{}': no manifest found at '{}' (was the folder cleared?)", table_name, dir));
}

}  // namespace bumblebee
