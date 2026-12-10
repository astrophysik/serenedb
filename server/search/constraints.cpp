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

#include "search/constraints.h"

#include <absl/algorithm/container.h>

#include <array>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/common/allocator.hpp>
#include <duckdb/common/vector_operations/vector_operations.hpp>
#include <duckdb/execution/expression_executor.hpp>
#include <duckdb/parser/constraints/foreign_key_constraint.hpp>
#include <duckdb/parser/constraints/unique_constraint.hpp>
#include <duckdb/planner/binder.hpp>
#include <duckdb/planner/constraints/bound_check_constraint.hpp>
#include <duckdb/planner/constraints/bound_not_null_constraint.hpp>
#include <duckdb/storage/data_table.hpp>
#include <iresearch/index/table_filter_iterator.hpp>
#include <iresearch/utils/assert.hpp>
#include <iresearch/utils/pg/errcodes.hpp>
#include <iresearch/utils/pg/sql_exception_macro.hpp>
#include <iresearch/utils/type_limits.hpp>

#include "catalog/base_catalog.h"
#include "catalog/dependency.h"
#include "catalog/entry/search_table.h"
#include "connector/column_id.h"
#include "connector/constraint_keys.h"
#include "connector/full_scanner.h"
#include "search/store.h"
#include "search/store_version.h"

namespace sdb::search {
namespace {

const catalog::SearchTableEntry* TableByOid(
  const catalog::SearchTableEntry& table, duckdb::idx_t oid,
  duckdb::CatalogTransaction transaction) {
  if (!oid) {
    return nullptr;
  }
  const auto entry =
    table.catalog.Cast<catalog::BaseCatalog>().Oids().Find(transaction, oid);
  if (!entry || !catalog::IsSearchTable(*entry)) {
    return nullptr;
  }
  return &entry->Cast<catalog::SearchTableEntry>();
}

const catalog::SearchTableEntry* ReferencedTable(
  const catalog::SearchTableEntry& table,
  const duckdb::ForeignKeyConstraint& fk,
  duckdb::CatalogTransaction transaction) {
  if (fk.info.type == duckdb::ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE) {
    return &table;
  }
  return TableByOid(table, catalog::ReferencedTableOid(table, fk), transaction);
}

const duckdb::Constraint* ReferencedKey(
  const catalog::SearchTableEntry& parent,
  std::span<const duckdb::Identifier> columns) {
  const auto& parent_columns = parent.GetColumns();
  for (const auto& constraint : parent.GetConstraints()) {
    if (constraint->type != duckdb::ConstraintType::UNIQUE) {
      continue;
    }
    const auto indexes =
      constraint->Cast<duckdb::UniqueConstraint>().GetLogicalIndexes(
        parent_columns);
    if (indexes.size() == columns.size() &&
        absl::c_all_of(columns, [&](const duckdb::Identifier& name) {
          return parent_columns.ColumnExists(name) &&
                 absl::c_linear_search(
                   indexes, parent_columns.GetColumn(name).Logical());
        })) {
      return constraint.get();
    }
  }
  return nullptr;
}

}  // namespace

TableKeys TableKeys::Resolve(const catalog::SearchTableEntry& table,
                             duckdb::CatalogTransaction transaction) {
  TableKeys keys;
  const auto& columns = table.GetColumns();
  const auto add_column = [&](KeySpec& spec,
                              const duckdb::ColumnDefinition& column) {
    spec.key.columns.push_back(connector::TableColumnId(column));
    spec.names.push_back(column.Name().GetIdentifierName());
    spec.types.push_back(column.Type());
  };
  for (const auto& constraint : table.GetConstraints()) {
    if (constraint->type == duckdb::ConstraintType::UNIQUE) {
      const auto& unique = constraint->Cast<duckdb::UniqueConstraint>();
      KeySpec spec{.kind = KeyKind::Unique,
                   .key = {.field = constraint->oid},
                   .constraint = constraint->constraint_name,
                   .deferred = unique.IsDeferred()};
      for (const auto index : unique.GetLogicalIndexes(columns)) {
        add_column(spec, columns.GetColumn(index));
      }
      keys._specs.push_back(std::move(spec));
      continue;
    }
    if (constraint->type != duckdb::ConstraintType::FOREIGN_KEY) {
      continue;
    }
    const auto& fk = constraint->Cast<duckdb::ForeignKeyConstraint>();
    if (!fk.info.IsAppendConstraint()) {
      continue;
    }
    KeySpec spec{.kind = KeyKind::Reference,
                 .key = {.field = constraint->oid},
                 .constraint = constraint->constraint_name,
                 .referenced = fk.info.table};
    const auto* parent = ReferencedTable(table, fk, transaction);
    const auto* referenced =
      parent ? ReferencedKey(*parent, fk.pk_columns) : nullptr;
    if (parent && !referenced) {
      THROW_SQL_ERROR(
        ERR_CODE(ERRCODE_INVALID_FOREIGN_KEY),
        ERR_MSG("there is no unique constraint matching given keys for "
                "referenced table \"",
                parent->name.GetIdentifierName(), "\""));
    }
    if (!referenced) {
      for (const auto& name : fk.fk_columns) {
        add_column(spec, columns.GetColumn(name));
      }
      keys._specs.push_back(std::move(spec));
      continue;
    }
    spec.self_reference =
      fk.info.type == duckdb::ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE;
    spec.referenced_table = parent->oid;
    spec.referenced_field = referenced->oid;
    const auto& parent_columns = parent->GetColumns();
    duckdb::vector<duckdb::LogicalType> own_types;
    for (const auto index :
         referenced->Cast<duckdb::UniqueConstraint>().GetLogicalIndexes(
           parent_columns)) {
      const auto& parent_column = parent_columns.GetColumn(index);
      const auto at =
        absl::c_find_if(fk.pk_columns,
                        [&](const auto& name) {
                          return parent_columns.GetColumn(name).Logical() ==
                                 index;
                        }) -
        fk.pk_columns.begin();
      const auto& column = columns.GetColumn(fk.fk_columns[at]);
      spec.key.columns.push_back(connector::TableColumnId(column));
      spec.names.push_back(column.Name().GetIdentifierName());
      spec.types.push_back(parent_column.Type());
      own_types.push_back(column.Type());
    }
    if (!absl::c_equal(own_types, spec.types,
                       [](const auto& own, const auto& referenced) {
                         return own == referenced &&
                                duckdb::StringType::GetCollation(own) ==
                                  duckdb::StringType::GetCollation(referenced);
                       })) {
      spec.key.types = spec.types;
    }
    auto referencing = std::make_shared<const Referencing>(
      Referencing{.table = table.Storage()->GetId(),
                  .field = spec.key.field,
                  .referenced = spec.referenced_field});
    parent->Storage()->AddReferencing(referencing);
    keys._referencing.push_back(std::move(referencing));
    keys._specs.push_back(std::move(spec));
  }
  return keys;
}

bool TableKeys::Has(irs::field_id field) const noexcept {
  return absl::c_any_of(
    _specs, [&](const KeySpec& spec) { return spec.key.field == field; });
}

void TableKeys::Apply(StoreLayout& store) const {
  std::vector<catalog::ConstraintKey> keys;
  keys.reserve(_specs.size());
  for (const auto& spec : _specs) {
    keys.push_back(spec.key);
  }
  store.SetConstraintKeys(std::move(keys));
}

bool KeysColumn(const catalog::InvertedIndexConfig& config,
                irs::field_id column) noexcept {
  return absl::c_any_of(config.constraint_keys,
                        [&](const catalog::ConstraintKey& key) {
                          return absl::c_linear_search(key.columns, column);
                        });
}

const catalog::SearchTableEntry* ReferencedTable(
  const catalog::SearchTableEntry& table, const KeySpec& spec,
  duckdb::CatalogTransaction transaction) {
  return TableByOid(table,
                    spec.self_reference ? table.oid : spec.referenced_table,
                    transaction);
}

std::vector<ReferencingKey> LiveReferencing(
  const catalog::SearchTableEntry& table,
  std::span<const std::shared_ptr<const Referencing>> referencing,
  irs::field_id field, duckdb::CatalogTransaction transaction) {
  std::vector<ReferencingKey> live;
  auto& oids = table.catalog.Cast<catalog::BaseCatalog>().Oids();
  for (const auto& reference : referencing) {
    if (reference->referenced != field ||
        absl::c_any_of(live, [&](const ReferencingKey& key) {
          return key.table->oid == reference->table &&
                 key.spec->key.field == reference->field;
        })) {
      continue;
    }
    auto entry = oids.Find(transaction, reference->table);
    if (!entry || !catalog::IsSearchTable(*entry)) {
      continue;
    }
    auto& child = entry->Cast<catalog::SearchTableEntry>();
    const auto& specs = child.KeySpecs();
    const auto spec = absl::c_find_if(specs, [&](const KeySpec& candidate) {
      return candidate.kind == KeyKind::Reference &&
             candidate.key.field == reference->field &&
             candidate.referenced_field == field;
    });
    if (spec == specs.end()) {
      continue;
    }
    const auto* referenced = ReferencedTable(child, *spec, transaction);
    if (referenced && referenced->Storage() == table.Storage()) {
      live.push_back({.table = &child, .spec = &*spec});
    }
  }
  return live;
}

KeySpec UniqueIndexKey(const catalog::SearchTableEntry& table,
                       irs::field_id field, std::string name,
                       std::span<const UniqueIndexPart> parts) {
  KeySpec spec{.kind = KeyKind::Unique,
               .key = {.field = field},
               .constraint = std::move(name)};
  for (const auto& part : parts) {
    if (!part.expression.empty()) {
      spec.key.columns.push_back(irs::field_limits::invalid());
      spec.names.push_back(part.text);
      spec.types.push_back(part.type);
      continue;
    }
    const auto& column = table.GetColumns().GetColumn(part.column);
    spec.key.columns.push_back(connector::TableColumnId(column));
    spec.names.push_back(column.Name().GetIdentifierName());
    spec.types.push_back(column.Type());
  }
  if (absl::c_any_of(parts, [](const UniqueIndexPart& part) {
        return !part.expression.empty();
      })) {
    for (const auto& part : parts) {
      spec.key.expressions.push_back(part.expression);
    }
  }
  return spec;
}

std::optional<KeySpec> IndexKeySpec(const catalog::SearchTableEntry& table,
                                    const catalog::ConstraintKey& key,
                                    duckdb::CatalogTransaction transaction) {
  const auto entry = table.catalog.Cast<catalog::BaseCatalog>().Oids().Find(
    transaction, key.field);
  if (!entry || entry->type != duckdb::CatalogType::INDEX_ENTRY) {
    return std::nullopt;
  }
  KeySpec spec{.kind = KeyKind::Unique,
               .key = key,
               .constraint = entry->name.GetIdentifierName()};
  const auto& config = entry->Cast<catalog::InvertedIndexEntry>().Config();
  for (size_t i = 0; i != key.columns.size(); ++i) {
    if (i < key.expressions.size() && !key.expressions[i].empty()) {
      const auto found =
        absl::c_find_if(config->keys, [&](const catalog::InvertedIndexKey& k) {
          return k.normalized_expression == key.expressions[i];
        });
      SDB_ASSERT(found != config->keys.end());
      spec.names.push_back(found->expression_text);
      spec.types.push_back(found->type);
      continue;
    }
    for (const auto& column : table.GetColumns().Logical()) {
      if (connector::TableColumnId(column) == key.columns[i]) {
        spec.names.push_back(column.Name().GetIdentifierName());
        spec.types.push_back(column.Type());
      }
    }
  }
  return spec;
}

void ThrowDuplicate(duckdb::ClientContext& context, const KeySpec& spec,
                    std::string_view key) {
  THROW_SQL_ERROR(ERR_CODE(ERRCODE_UNIQUE_VIOLATION),
                  ERR_MSG("duplicate key value violates unique constraint \"",
                          spec.constraint, "\""),
                  ERR_DETAIL("Key ",
                             connector::ConstraintKeyText(
                               context, key, spec.names, spec.types),
                             " already exists."));
}

void ThrowNotUnique(duckdb::ClientContext& context, const KeySpec& spec,
                    std::string_view key) {
  THROW_SQL_ERROR(
    ERR_CODE(ERRCODE_UNIQUE_VIOLATION),
    ERR_MSG("could not create unique index \"", spec.constraint, "\""),
    ERR_DETAIL(
      "Key ",
      connector::ConstraintKeyText(context, key, spec.names, spec.types),
      " is duplicated."));
}

void ThrowMissingReference(duckdb::ClientContext& context,
                           const catalog::SearchTableEntry& table,
                           const KeySpec& spec, std::string_view key) {
  THROW_SQL_ERROR(
    ERR_CODE(ERRCODE_FOREIGN_KEY_VIOLATION),
    ERR_MSG("insert or update on table \"", table.name.GetIdentifierName(),
            "\" violates foreign key constraint \"", spec.constraint, "\""),
    ERR_DETAIL(
      "Key ",
      connector::ConstraintKeyText(context, key, spec.names, spec.types),
      " is not present in table \"", spec.referenced.GetIdentifierName(),
      "\"."));
}

void ThrowStillReferenced(duckdb::ClientContext& context,
                          const catalog::SearchTableEntry& table,
                          const KeySpec& unique,
                          const ReferencingKey& referencing,
                          std::string_view key) {
  const auto& child = referencing.table->name.GetIdentifierName();
  THROW_SQL_ERROR(
    ERR_CODE(ERRCODE_FOREIGN_KEY_VIOLATION),
    ERR_MSG("update or delete on table \"", table.name.GetIdentifierName(),
            "\" violates foreign key constraint \"",
            referencing.spec->constraint, "\" on table \"", child, "\""),
    ERR_DETAIL(
      "Key ",
      connector::ConstraintKeyText(context, key, unique.names, unique.types),
      " is still referenced from table \"", child, "\"."));
}

RowConstraint::RowConstraint(const duckdb::TableCatalogEntry& table,
                             const duckdb::BoundConstraint& bound,
                             duckdb::idx_t oid)
  : _type{bound.type},
    _oid{oid},
    _types{table.GetTypes()},
    _table{table.name.GetIdentifierName()} {
  const auto& columns = table.GetColumns();
  const auto read = [&](duckdb::PhysicalIndex index) {
    _columns.push_back(irs::ColumnstoreProjection{
      .output_slot = index.index,
      .column_id = connector::TableColumnId(columns.GetColumn(index))});
  };
  if (_type == duckdb::ConstraintType::NOT_NULL) {
    const auto index = bound.Cast<duckdb::BoundNotNullConstraint>().index;
    _column = index.index;
    _name = columns.GetColumn(index).Name().GetIdentifierName();
    read(index);
    return;
  }
  const auto& check = bound.Cast<duckdb::BoundCheckConstraint>();
  _check = check.expression->Copy();
  _name = check.source.constraint_name;
  absl::c_for_each(check.bound_columns, read);
}

bool RowConstraint::Reads(irs::field_id column) const noexcept {
  return absl::c_any_of(_columns, [&](const irs::ColumnstoreProjection& read) {
    return read.column_id == column;
  });
}

void RowConstraint::ThrowViolation(CheckedRows checked) const {
  if (_type == duckdb::ConstraintType::NOT_NULL) {
    if (checked == CheckedRows::Existing) {
      THROW_SQL_ERROR(ERR_CODE(ERRCODE_NOT_NULL_VIOLATION),
                      ERR_MSG("column \"", _name, "\" of relation \"", _table,
                              "\" contains null values"));
    }
    THROW_SQL_ERROR(
      ERR_CODE(ERRCODE_NOT_NULL_VIOLATION),
      ERR_MSG("null value in column \"", _name, "\" of relation \"", _table,
              "\" violates not-null constraint"));
  }
  if (checked == CheckedRows::Existing) {
    THROW_SQL_ERROR(ERR_CODE(ERRCODE_CHECK_VIOLATION),
                    ERR_MSG("check constraint \"", _name, "\" of relation \"",
                            _table, "\" is violated by some row"));
  }
  THROW_SQL_ERROR(ERR_CODE(ERRCODE_CHECK_VIOLATION),
                  ERR_MSG("new row for relation \"", _table,
                          "\" violates check constraint \"", _name, "\""));
}

void RowConstraint::CheckRows(duckdb::ClientContext& context,
                              duckdb::DataChunk& rows,
                              CheckedRows checked) const {
  if (_type == duckdb::ConstraintType::NOT_NULL) {
    if (duckdb::VectorOperations::HasNull(rows.data[_column])) {
      ThrowViolation(checked);
    }
    return;
  }
  duckdb::ExpressionExecutor executor{context, *_check};
  duckdb::Vector result{duckdb::LogicalType::INTEGER};
  executor.ExecuteExpression(rows, result);
  for (const auto entry : result.Values<int32_t>()) {
    if (entry.IsValid() && entry.GetValue() == 0) {
      ThrowViolation(checked);
    }
  }
}

uint64_t RowConstraint::CheckSegment(duckdb::ClientContext& context,
                                     const irs::SegmentView& segment,
                                     const irs::DocumentMask* docs,
                                     const irs::DocumentMask* removed,
                                     CheckedRows checked) const {
  duckdb::DataChunk chunk;
  chunk.Initialize(duckdb::Allocator::Get(context), _types);
  irs::ColFilterStateCache filter_states;
  duckdb::SelectionVector live{STANDARD_VECTOR_SIZE +
                               irs::doc_limits::kDocsSlack};
  duckdb::SelectionVector kept{STANDARD_VECTOR_SIZE};
  uint64_t read = 0;
  const auto check = [&](duckdb::DataChunk& rows, uint64_t row,
                         std::span<const duckdb::sel_t> live_rows) {
    context.InterruptCheck();
    if (removed) {
      duckdb::idx_t count = 0;
      for (duckdb::idx_t i = 0; i != rows.size(); ++i) {
        const auto at = live_rows.empty() ? i : live_rows[i];
        if (!removed->Contains(
              static_cast<irs::doc_id_t>(irs::doc_limits::min() + row + at))) {
          kept.set_index(count++, i);
        }
      }
      if (count == 0) {
        return true;
      }
      if (count != rows.size()) {
        rows.Slice(kept, count);
      }
    }
    read += rows.size();
    CheckRows(context, rows, checked);
    return true;
  };
  if (!docs) {
    connector::ScanLiveRows(context, segment, 0, segment.Docs(), _columns,
                            filter_states, live, chunk, check);
    return read;
  }
  irs::DocumentMask::Cursor cursor{*docs};
  std::array<irs::MaskRun, 64> runs;
  while (const auto count = cursor.ReadRuns(runs)) {
    for (const auto& run : std::span{runs}.first(count)) {
      connector::ScanLiveRows(context, segment,
                              run.min - irs::doc_limits::min(),
                              run.max + 1 - irs::doc_limits::min(), _columns,
                              filter_states, live, chunk, check);
    }
  }
  return read;
}

std::vector<std::shared_ptr<const RowConstraint>> BindRowConstraints(
  duckdb::ClientContext& context, const catalog::SearchTableEntry& table) {
  auto binder =
    duckdb::Binder::CreateTableBinder(context, table.ParentSchema(context));
  std::vector<std::shared_ptr<const RowConstraint>> bound;
  for (const auto& constraint : table.GetConstraints()) {
    if (constraint->type == duckdb::ConstraintType::CHECK ||
        constraint->type == duckdb::ConstraintType::NOT_NULL) {
      bound.push_back(std::make_shared<const RowConstraint>(
        table,
        *binder->BindConstraint(*constraint, table.name, table.GetColumns()),
        constraint->oid));
    }
  }
  return bound;
}

void CheckStoredRows(duckdb::ClientContext& context,
                     const StoreVersion& version,
                     const RowConstraint& constraint) {
  version.OpenColumns();
  for (const auto& segment : version.Segments()) {
    constraint.CheckSegment(context, segment, nullptr, nullptr,
                            CheckedRows::Existing);
  }
}

void CheckNewRows(
  duckdb::ClientContext& context, const duckdb::TableCatalogEntry& table,
  const duckdb::vector<duckdb::unique_ptr<duckdb::BoundConstraint>>&
    constraints,
  duckdb::DataChunk& rows) {
  duckdb::DataTable::VerifyRowConstraints(context, table, constraints, rows);
}

void CheckNewRows(duckdb::ClientContext& context,
                  const duckdb::TableCatalogEntry& table,
                  const duckdb::BoundConstraint& constraint,
                  duckdb::DataChunk& rows) {
  duckdb::DataTable::VerifyRowConstraint(context, table, constraint, rows);
}

}  // namespace sdb::search
