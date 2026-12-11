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
#include <duckdb/parser/constraints/check_constraint.hpp>
#include <duckdb/parser/constraints/foreign_key_constraint.hpp>
#include <duckdb/parser/constraints/not_null_constraint.hpp>
#include <duckdb/parser/constraints/unique_constraint.hpp>
#include <duckdb/parser/expression/cast_expression.hpp>
#include <duckdb/parser/expression/columnref_expression.hpp>
#include <duckdb/parser/expression/comparison_expression.hpp>
#include <duckdb/parser/expression/constant_expression.hpp>
#include <duckdb/parser/expression/operator_expression.hpp>
#include <duckdb/parser/parsed_data/create_table_info.hpp>
#include <duckdb/planner/binder.hpp>
#include <duckdb/planner/constraints/bound_check_constraint.hpp>
#include <duckdb/planner/constraints/bound_not_null_constraint.hpp>
#include <duckdb/planner/expression_binder.hpp>
#include <duckdb/storage/data_table.hpp>
#include <iresearch/index/table_filter_iterator.hpp>
#include <iresearch/utils/assert.hpp>
#include <iresearch/utils/parallel_for.hpp>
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

namespace {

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

TableKeys ResolveTableKeys(const catalog::SearchTableEntry& table,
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
      keys.specs.push_back(std::move(spec));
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
      keys.specs.push_back(std::move(spec));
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
    keys.referencing.push_back(std::move(referencing));
    keys.specs.push_back(std::move(spec));
  }
  return keys;
}

bool IndexesColumn(const catalog::InvertedIndexConfig& config,
                   irs::field_id column) noexcept {
  return config.ReadsColumn(column) ||
         absl::c_any_of(config.constraint_keys,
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

bool IsRowConstraint(const duckdb::Constraint& constraint) noexcept {
  return constraint.type == duckdb::ConstraintType::CHECK ||
         constraint.type == duckdb::ConstraintType::NOT_NULL;
}

std::vector<duckdb::idx_t> RowConstraintOids(
  const duckdb::TableCatalogEntry& table) {
  std::vector<duckdb::idx_t> oids;
  for (const auto& constraint : table.GetConstraints()) {
    if (IsRowConstraint(*constraint)) {
      oids.push_back(constraint->oid);
    }
  }
  return oids;
}

bool IsNotNullOn(const duckdb::Constraint& constraint,
                 duckdb::LogicalIndex column) noexcept {
  return constraint.type == duckdb::ConstraintType::NOT_NULL &&
         constraint.Cast<duckdb::NotNullConstraint>().index == column;
}

bool HasNotNull(std::span<const duckdb::unique_ptr<duckdb::Constraint>> all,
                duckdb::LogicalIndex column) noexcept {
  return absl::c_any_of(all, [&](const auto& constraint) {
    return IsNotNullOn(*constraint, column);
  });
}

AddedConstraints ConstraintsAddedBy(const duckdb::TableCatalogEntry& table,
                                    const duckdb::AlterTableInfo& info) {
  AddedConstraints added;
  const auto apply_not_null = [&](duckdb::LogicalIndex column) {
    if (!HasNotNull(table.GetConstraints(), column)) {
      added.row_constraints.push_back(
        duckdb::make_uniq<duckdb::NotNullConstraint>(column));
    }
  };
  if (info.alter_table_type == duckdb::AlterTableType::SET_NOT_NULL) {
    const auto& path = info.Cast<duckdb::SetNotNullInfo>().column_path;
    if (path.size() == 1 && table.ColumnExists(path[0]) &&
        !table.GetColumn(path[0]).Generated()) {
      apply_not_null(table.GetColumn(path[0]).Logical());
    }
    return added;
  }
  if (info.alter_table_type != duckdb::AlterTableType::ADD_CONSTRAINT) {
    return added;
  }
  const auto& constraint = *info.Cast<duckdb::AddConstraintInfo>().constraint;
  switch (constraint.type) {
    case duckdb::ConstraintType::CHECK:
      added.row_constraints.push_back(constraint.Copy());
      break;
    case duckdb::ConstraintType::UNIQUE: {
      const auto& unique = constraint.Cast<duckdb::UniqueConstraint>();
      if (unique.IsPrimaryKey()) {
        if (table.GetPrimaryKey()) {
          break;
        }
        for (const auto column : unique.GetLogicalIndexes(table.GetColumns())) {
          apply_not_null(column);
        }
      }
      added.adds_key = true;
      break;
    }
    case duckdb::ConstraintType::FOREIGN_KEY:
      added.adds_key = constraint.Cast<duckdb::ForeignKeyConstraint>()
                         .info.IsAppendConstraint();
      break;
    default:
      break;
  }
  return added;
}

duckdb::unique_ptr<duckdb::ParsedExpression> ConstraintViolationPredicate(
  duckdb::Binder& binder, const duckdb::TableCatalogEntry& table,
  const duckdb::Constraint& constraint) {
  if (constraint.type == duckdb::ConstraintType::NOT_NULL) {
    const auto& column = table.GetColumns().GetColumn(
      constraint.Cast<duckdb::NotNullConstraint>().index);
    return duckdb::make_uniq<duckdb::OperatorExpression>(
      duckdb::ExpressionType::OPERATOR_IS_NULL,
      duckdb::make_uniq<duckdb::ColumnRefExpression>(column.Name()));
  }
  auto check = constraint.Cast<duckdb::CheckConstraint>().expression->Copy();
  auto bound = check->Copy();
  if (duckdb::ExpressionBinder{binder, binder.context}
        .Bind(bound)
        ->GetReturnType()
        .id() == duckdb::LogicalTypeId::BOOLEAN) {
    return duckdb::make_uniq<duckdb::OperatorExpression>(
      duckdb::ExpressionType::OPERATOR_NOT, std::move(check));
  }
  return duckdb::make_uniq<duckdb::ComparisonExpression>(
    duckdb::ExpressionType::COMPARE_EQUAL,
    duckdb::make_uniq<duckdb::CastExpression>(duckdb::LogicalType::INTEGER,
                                              std::move(check)),
    duckdb::make_uniq<duckdb::ConstantExpression>(duckdb::Literal::Integer(0)));
}

void NameCheckConstraint(const duckdb::TableCatalogEntry& table,
                         duckdb::Constraint& constraint) {
  auto definition =
    duckdb::unique_ptr_cast<duckdb::CreateInfo, duckdb::CreateTableInfo>(
      table.GetInfo());
  definition->constraints.push_back(constraint.Copy());
  definition->NameConstraints();
  constraint.constraint_name = definition->constraints.back()->constraint_name;
}

RowConstraint::RowConstraint(const duckdb::TableCatalogEntry& table,
                             duckdb::unique_ptr<duckdb::BoundConstraint> bound,
                             duckdb::idx_t oid)
  : _table{table},
    _bound{std::move(bound)},
    _type{_bound->type},
    _oid{oid},
    _types{table.GetTypes()} {
  const auto& columns = table.GetColumns();
  const auto read = [&](duckdb::PhysicalIndex index) {
    _projections.push_back(irs::ColumnstoreProjection{
      .output_slot = index.index,
      .column_id = connector::TableColumnId(columns.GetColumn(index))});
  };
  if (_type == duckdb::ConstraintType::NOT_NULL) {
    const auto index = _bound->Cast<duckdb::BoundNotNullConstraint>().index;
    _not_null_column = index.index;
    _name = columns.GetColumn(index).Name().GetIdentifierName();
    read(index);
    return;
  }
  const auto& check = _bound->Cast<duckdb::BoundCheckConstraint>();
  _name = check.source.constraint_name;
  absl::c_for_each(check.bound_columns, read);
}

bool RowConstraint::ReadsColumn(irs::field_id column) const noexcept {
  return absl::c_any_of(_projections,
                        [&](const irs::ColumnstoreProjection& read) {
                          return read.column_id == column;
                        });
}

void RowConstraint::ThrowViolation() const {
  const auto& table = _table.name.GetIdentifierName();
  if (_type == duckdb::ConstraintType::NOT_NULL) {
    THROW_SQL_ERROR(ERR_CODE(ERRCODE_NOT_NULL_VIOLATION),
                    ERR_MSG("column \"", _name, "\" of relation \"", table,
                            "\" contains null values"));
  }
  THROW_SQL_ERROR(ERR_CODE(ERRCODE_CHECK_VIOLATION),
                  ERR_MSG("check constraint \"", _name, "\" of relation \"",
                          table, "\" is violated by some row"));
}

uint64_t RowConstraint::CheckSegment(duckdb::ClientContext& context,
                                     const irs::SegmentView& segment,
                                     const irs::DocumentMask* selected,
                                     const irs::DocumentMask* skipped,
                                     CheckedRows checked) const {
  auto& allocator = duckdb::Allocator::Get(context);
  duckdb::vector<bool> read_columns(_types.size());
  for (const auto& column : _projections) {
    read_columns[column.output_slot] = true;
  }
  duckdb::DataChunk chunk;
  chunk.Initialize(allocator, _types, read_columns);
  std::optional<duckdb::ExpressionExecutor> executor;
  duckdb::DataChunk results;
  if (checked == CheckedRows::Existing &&
      _type == duckdb::ConstraintType::CHECK) {
    executor.emplace(context,
                     *_bound->Cast<duckdb::BoundCheckConstraint>().expression);
    results.Initialize(allocator, {duckdb::LogicalType::INTEGER});
  }
  irs::ColFilterStateCache filter_states;
  duckdb::SelectionVector live{STANDARD_VECTOR_SIZE +
                               irs::doc_limits::kDocsSlack};
  duckdb::SelectionVector kept{STANDARD_VECTOR_SIZE};
  uint64_t read = 0;
  const auto check = [&](duckdb::DataChunk& rows, uint64_t row,
                         std::span<const duckdb::sel_t> live_rows) {
    context.InterruptCheck();
    if (skipped) {
      duckdb::idx_t count = 0;
      for (duckdb::idx_t i = 0; i != rows.size(); ++i) {
        const auto at = live_rows.empty() ? i : live_rows[i];
        if (!skipped->Contains(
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
    if (checked == CheckedRows::New) {
      duckdb::DataTable::VerifyRowConstraint(context, _table, *_bound, rows);
    } else if (!executor) {
      if (duckdb::VectorOperations::HasNull(rows.data[_not_null_column])) {
        ThrowViolation();
      }
    } else {
      results.Reset();
      executor->ExecuteExpression(rows, results.data[0]);
      for (const auto entry : results.data[0].Values<int32_t>()) {
        if (entry.IsValid() && entry.GetValue() == 0) {
          ThrowViolation();
        }
      }
    }
    return true;
  };
  if (!selected) {
    connector::ScanLiveRows(context, segment, 0, segment.Docs(), _projections,
                            filter_states, live, chunk, check);
    return read;
  }
  irs::DocumentMask::Cursor cursor{*selected};
  std::array<irs::MaskRun, 64> runs;
  while (const auto count = cursor.ReadRuns(runs)) {
    for (const auto& run : std::span{runs}.first(count)) {
      connector::ScanLiveRows(context, segment,
                              run.min - irs::doc_limits::min(),
                              run.max + 1 - irs::doc_limits::min(),
                              _projections, filter_states, live, chunk, check);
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
    if (IsRowConstraint(*constraint)) {
      bound.push_back(std::make_shared<const RowConstraint>(
        table,
        binder->BindConstraint(*constraint, table.name, table.GetColumns()),
        constraint->oid));
    }
  }
  return bound;
}

void CheckStoredRows(duckdb::ClientContext& context,
                     const StoreVersion& version,
                     const RowConstraint& constraint) {
  version.OpenColumns();
  const auto segments = version.Segments();
  irs::On(context)(segments.size(), [&](size_t i) {
    constraint.CheckSegment(context, segments[i], nullptr, nullptr,
                            CheckedRows::Existing);
  });
}

}  // namespace sdb::search
