////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#pragma once

#include <cstdint>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/catalog/catalog_transaction.hpp>
#include <duckdb/common/identifier.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/types/data_chunk.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/parser/constraint.hpp>
#include <duckdb/parser/parsed_data/alter_table_info.hpp>
#include <duckdb/parser/parsed_expression.hpp>
#include <duckdb/planner/binder.hpp>
#include <duckdb/planner/bound_constraint.hpp>
#include <duckdb/planner/expression.hpp>
#include <iresearch/index/column_extract.hpp>
#include <iresearch/index/document_mask.hpp>
#include <iresearch/index/segment_view.hpp>
#include <iresearch/types.hpp>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "catalog/entry/inverted_index.h"
#include "catalog/entry/search_table.h"
#include "search/key_spec.h"
#include "search/store_version.h"

namespace sdb::search {

TableKeys ResolveTableKeys(const catalog::SearchTableEntry& table,
                           duckdb::CatalogTransaction transaction);

// An index or a key of the store with `config` reads `column`, so an in-place
// patch of it would leave them stale.
bool IndexesColumn(const catalog::InvertedIndexConfig& config,
                   irs::field_id column) noexcept;

// The search table `oid` in the catalog of `table`, as `transaction` sees it.
const catalog::SearchTableEntry* TableByOid(
  const catalog::SearchTableEntry& table, duckdb::idx_t oid,
  duckdb::CatalogTransaction transaction);

// The table reference key `spec` of `table` references, as `transaction`
// sees it.
const catalog::SearchTableEntry* ReferencedTable(
  const catalog::SearchTableEntry& table, const KeySpec& spec,
  duckdb::CatalogTransaction transaction);

struct ReferencingKey {
  catalog::SearchTableEntry* table = nullptr;
  const KeySpec* spec = nullptr;
};

// The foreign keys among `referencing` that reference unique key `field` of
// `table` and are still declared, as `transaction` sees them.
std::vector<ReferencingKey> LiveReferencing(
  const catalog::SearchTableEntry& table,
  std::span<const std::shared_ptr<const Referencing>> referencing,
  irs::field_id field, duckdb::CatalogTransaction transaction);

struct UniqueIndexPart {
  duckdb::Identifier column;
  std::string expression;
  std::string text;
  duckdb::LogicalType type;
};

KeySpec UniqueIndexKey(const catalog::SearchTableEntry& table,
                       irs::field_id field, std::string name,
                       std::span<const UniqueIndexPart> parts);

std::optional<KeySpec> IndexKeySpec(const catalog::SearchTableEntry& table,
                                    const catalog::ConstraintKey& key,
                                    duckdb::CatalogTransaction transaction);

[[noreturn]] void ThrowDuplicate(duckdb::ClientContext& context,
                                 const KeySpec& spec, std::string_view key);
[[noreturn]] void ThrowNotUnique(duckdb::ClientContext& context,
                                 const KeySpec& spec, std::string_view key);
[[noreturn]] void ThrowMissingReference(duckdb::ClientContext& context,
                                        const catalog::SearchTableEntry& table,
                                        const KeySpec& spec,
                                        std::string_view key);
[[noreturn]] void ThrowStillReferenced(duckdb::ClientContext& context,
                                       const catalog::SearchTableEntry& table,
                                       const KeySpec& unique,
                                       const ReferencingKey& referencing,
                                       std::string_view key);

bool IsRowConstraint(const duckdb::Constraint& constraint) noexcept;
std::vector<duckdb::idx_t> RowConstraintOids(
  const duckdb::TableCatalogEntry& table);
bool IsNotNullOn(const duckdb::Constraint& constraint,
                 duckdb::LogicalIndex column) noexcept;
bool HasNotNull(std::span<const duckdb::unique_ptr<duckdb::Constraint>> all,
                duckdb::LogicalIndex column) noexcept;

struct AddedConstraints {
  std::vector<duckdb::unique_ptr<duckdb::Constraint>> row_constraints;
  bool adds_key = false;
};

AddedConstraints ConstraintsAddedBy(const duckdb::TableCatalogEntry& table,
                                    const duckdb::AlterTableInfo& info);
// True for the rows of `table` that violate `constraint`, for `binder`, which
// has the table bound. A CHECK holds as CheckBinder checks it: where its value
// cast to INTEGER is not 0.
duckdb::unique_ptr<duckdb::ParsedExpression> ConstraintViolationPredicate(
  duckdb::Binder& binder, const duckdb::TableCatalogEntry& table,
  const duckdb::Constraint& constraint);
void NameCheckConstraint(const duckdb::TableCatalogEntry& table,
                         duckdb::Constraint& constraint);

enum class CheckedRows : uint8_t {
  Existing,
  New,
};

class RowConstraint {
 public:
  RowConstraint(const duckdb::TableCatalogEntry& table,
                duckdb::unique_ptr<duckdb::BoundConstraint> bound,
                duckdb::idx_t oid = 0);

  duckdb::ConstraintType Type() const noexcept { return _type; }
  duckdb::idx_t Oid() const noexcept { return _oid; }
  const std::string& Name() const noexcept { return _name; }
  bool ReadsColumn(irs::field_id column) const noexcept;
  uint64_t CheckSegment(duckdb::ClientContext& context,
                        const irs::SegmentView& segment,
                        const irs::DocumentMask* selected,
                        const irs::DocumentMask* skipped,
                        CheckedRows checked) const;
  [[noreturn]] void ThrowViolation() const;

 private:
  const duckdb::TableCatalogEntry& _table;
  duckdb::unique_ptr<duckdb::BoundConstraint> _bound;
  duckdb::ConstraintType _type;
  duckdb::idx_t _oid;
  duckdb::idx_t _not_null_column = 0;
  std::vector<irs::ColumnstoreProjection> _projections;
  duckdb::vector<duckdb::LogicalType> _types;
  std::string _name;
};

std::vector<std::shared_ptr<const RowConstraint>> BindRowConstraints(
  duckdb::ClientContext& context, const catalog::SearchTableEntry& table);

void CheckStoredRows(duckdb::ClientContext& context,
                     const StoreVersion& version,
                     const RowConstraint& constraint);

}  // namespace sdb::search
