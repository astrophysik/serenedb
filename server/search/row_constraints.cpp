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

#include "search/row_constraints.h"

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

#include "catalog/entry/search_table.h"
#include "connector/column_id.h"
#include "connector/full_scanner.h"
#include "search/store_version.h"

namespace sdb::search {
bool IndexesColumn(const catalog::InvertedIndexConfig& config,
                   irs::field_id column) noexcept {
  return config.ReadsColumn(column) ||
         absl::c_any_of(config.constraint_keys,
                        [&](const catalog::ConstraintKey& key) {
                          return absl::c_linear_search(key.columns, column);
                        });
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
