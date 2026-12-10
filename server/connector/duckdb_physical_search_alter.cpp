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

#include "connector/duckdb_physical_search_alter.h"

#include <absl/algorithm/container.h>

#include <duckdb/common/vector_operations/vector_operations.hpp>
#include <duckdb/main/table_description.hpp>
#include <duckdb/parser/constraints/check_constraint.hpp>
#include <duckdb/parser/constraints/foreign_key_constraint.hpp>
#include <duckdb/parser/constraints/not_null_constraint.hpp>
#include <duckdb/parser/constraints/unique_constraint.hpp>
#include <duckdb/parser/expression/columnref_expression.hpp>
#include <duckdb/parser/expression/conjunction_expression.hpp>
#include <duckdb/parser/expression/operator_expression.hpp>
#include <duckdb/parser/parsed_data/create_table_info.hpp>
#include <duckdb/parser/tableref/basetableref.hpp>
#include <duckdb/planner/expression_binder/where_binder.hpp>
#include <duckdb/planner/operator/logical_alter.hpp>
#include <duckdb/planner/operator/logical_empty_result.hpp>
#include <duckdb/planner/operator/logical_filter.hpp>
#include <duckdb/planner/operator/logical_projection.hpp>
#include <iresearch/utils/system_compiler.hpp>
#include <memory>
#include <span>
#include <vector>

#include "catalog/entry/search_table.h"
#include "pg/connection_context.h"
#include "search/compaction_claims.h"
#include "search/constraints.h"
#include "search/store.h"
#include "search/writes.h"

namespace sdb::connector {
namespace {

using catalog::SearchTableEntry;

bool HasNotNull(const duckdb::TableCatalogEntry& table,
                duckdb::LogicalIndex column) {
  return absl::c_any_of(table.GetConstraints(), [&](const auto& constraint) {
    return constraint->type == duckdb::ConstraintType::NOT_NULL &&
           constraint->template Cast<duckdb::NotNullConstraint>().index ==
             column;
  });
}

std::vector<duckdb::idx_t> DeclaredRowConstraints(
  const duckdb::TableCatalogEntry& table) {
  std::vector<duckdb::idx_t> declared;
  for (const auto& constraint : table.GetConstraints()) {
    if (constraint->type == duckdb::ConstraintType::CHECK ||
        constraint->type == duckdb::ConstraintType::NOT_NULL) {
      declared.push_back(constraint->oid);
    }
  }
  return declared;
}

struct NewConstraints {
  std::vector<duckdb::unique_ptr<duckdb::Constraint>> constraints;
  bool has_key_constraint = false;
};

NewConstraints NewConstraintsOf(const SearchTableEntry& table,
                                const duckdb::AlterTableInfo& info) {
  NewConstraints new_constraints;
  const auto not_null = [&](duckdb::LogicalIndex column) {
    if (!HasNotNull(table, column)) {
      new_constraints.constraints.push_back(
        duckdb::make_uniq<duckdb::NotNullConstraint>(column));
    }
  };
  if (info.alter_table_type == duckdb::AlterTableType::SET_NOT_NULL) {
    const auto& path = info.Cast<duckdb::SetNotNullInfo>().column_path;
    if (path.size() == 1 && table.ColumnExists(path[0]) &&
        !table.GetColumn(path[0]).Generated()) {
      not_null(table.GetColumn(path[0]).Logical());
    }
    return new_constraints;
  }
  if (info.alter_table_type != duckdb::AlterTableType::ADD_CONSTRAINT) {
    return new_constraints;
  }
  const auto& constraint = *info.Cast<duckdb::AddConstraintInfo>().constraint;
  switch (constraint.type) {
    case duckdb::ConstraintType::CHECK:
      new_constraints.constraints.push_back(constraint.Copy());
      break;
    case duckdb::ConstraintType::UNIQUE: {
      const auto& unique = constraint.Cast<duckdb::UniqueConstraint>();
      if (unique.IsPrimaryKey()) {
        if (table.GetPrimaryKey()) {
          break;
        }
        for (const auto column : unique.GetLogicalIndexes(table.GetColumns())) {
          not_null(column);
        }
      }
      new_constraints.has_key_constraint = true;
      break;
    }
    case duckdb::ConstraintType::FOREIGN_KEY:
      new_constraints.has_key_constraint =
        constraint.Cast<duckdb::ForeignKeyConstraint>()
          .info.IsAppendConstraint();
      break;
    default:
      break;
  }
  return new_constraints;
}

duckdb::unique_ptr<duckdb::ParsedExpression> ViolationPredicate(
  const SearchTableEntry& table, const duckdb::Constraint& constraint) {
  if (constraint.type == duckdb::ConstraintType::NOT_NULL) {
    const auto& column = table.GetColumns().GetColumn(
      constraint.Cast<duckdb::NotNullConstraint>().index);
    return duckdb::make_uniq<duckdb::OperatorExpression>(
      duckdb::ExpressionType::OPERATOR_IS_NULL,
      duckdb::make_uniq<duckdb::ColumnRefExpression>(column.Name()));
  }
  return duckdb::make_uniq<duckdb::OperatorExpression>(
    duckdb::ExpressionType::OPERATOR_NOT,
    constraint.Cast<duckdb::CheckConstraint>().expression->Copy());
}

void AssignCheckName(const SearchTableEntry& table,
                     duckdb::Constraint& constraint) {
  if (!constraint.constraint_name.empty()) {
    return;
  }
  auto definition =
    duckdb::unique_ptr_cast<duckdb::CreateInfo, duckdb::CreateTableInfo>(
      table.GetInfo());
  definition->constraints.push_back(constraint.Copy());
  definition->NameConstraints();
  constraint.constraint_name = definition->constraints.back()->constraint_name;
}

duckdb::unique_ptr<duckdb::LogicalOperator> ViolationScanPlan(
  duckdb::Binder& binder, const SearchTableEntry& table,
  std::span<const duckdb::unique_ptr<duckdb::Constraint>> constraints,
  duckdb::unique_ptr<duckdb::LogicalOperator> scan) {
  duckdb::WhereBinder where{binder, binder.context};
  duckdb::unique_ptr<duckdb::ParsedExpression> predicate;
  for (const auto& constraint : constraints) {
    auto one = ViolationPredicate(table, *constraint);
    predicate = predicate ? duckdb::make_uniq<duckdb::ConjunctionExpression>(
                              duckdb::ExpressionType::CONJUNCTION_OR,
                              std::move(predicate), std::move(one))
                          : std::move(one);
  }
  auto filter = duckdb::make_uniq<duckdb::LogicalFilter>(where.Bind(predicate));
  filter->AddChild(std::move(scan));
  if (constraints.size() == 1) {
    return filter;
  }
  duckdb::vector<duckdb::unique_ptr<duckdb::Expression>> projections;
  for (const auto& constraint : constraints) {
    duckdb::unique_ptr<duckdb::ParsedExpression> column =
      duckdb::make_uniq<duckdb::ColumnRefExpression>(
        table.GetColumns()
          .GetColumn(constraint->Cast<duckdb::NotNullConstraint>().index)
          .Name());
    projections.push_back(where.Bind(column));
  }
  auto projection = duckdb::make_uniq<duckdb::LogicalProjection>(
    binder.GenerateTableIndex(), std::move(projections));
  projection->AddChild(std::move(filter));
  return projection;
}

const SearchTableEntry& TableToAlter(duckdb::ClientContext& context,
                                     const duckdb::AlterTableInfo& info) {
  return duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
           context, info.GetQualifiedName())
    .Cast<SearchTableEntry>();
}

class AlterGlobalState final : public duckdb::GlobalSinkState {
 public:
  AlterGlobalState(duckdb::ClientContext& context,
                   const SearchTableEntry& table,
                   const duckdb::AlterTableInfo& info,
                   const NewConstraints& new_constraints)
    : _declared_row_constraints{DeclaredRowConstraints(table)},
      _info{info},
      _store{table.Storage()},
      _has_key_constraint{new_constraints.has_key_constraint} {
    for (const auto& spec : table.KeySpecs()) {
      _declared_keys.push_back(spec.key.field);
    }
    auto binder =
      duckdb::Binder::CreateTableBinder(context, table.ParentSchema(context));
    for (const auto& constraint : new_constraints.constraints) {
      _constraints.push_back(std::make_shared<const search::RowConstraint>(
        table,
        *binder->BindConstraint(*constraint, table.name, table.GetColumns())));
    }
    if (!_has_key_constraint && !_constraints.empty()) {
      _floor = _store->ArmCompactionFloor(context);
    }
  }

  [[noreturn]] void Violation(duckdb::DataChunk& violating) {
    _floor = {};
    if (_constraints.size() == 1) {
      _constraints.front()->ThrowViolation(search::CheckedRows::Existing);
    }
    for (size_t i = 0; i != _constraints.size(); ++i) {
      if (duckdb::VectorOperations::HasNull(violating.data[i])) {
        _constraints[i]->ThrowViolation(search::CheckedRows::Existing);
      }
    }
    SDB_UNREACHABLE();
  }

  void VerifyRestConstraints(duckdb::ClientContext& context) {
    const auto& table = TableToAlter(context, _info);
    auto& writes = ConnectionContext::Get(context).Transaction().SearchTxn();
    std::vector<std::shared_ptr<const search::RowConstraint>> added;
    for (const auto& constraint : search::BindRowConstraints(context, table)) {
      if (!absl::c_linear_search(_declared_row_constraints,
                                 constraint->Oid())) {
        writes.VerifyRows(table, constraint);
        added.push_back(constraint);
      }
    }
    SDB_ASSERT(absl::c_is_permutation(
      added, _constraints, [](const auto& lhs, const auto& rhs) {
        return lhs->Type() == rhs->Type() && lhs->Name() == rhs->Name();
      }));
    if (_has_key_constraint) {
      // todo Is it Ok?
      table.RewriteRows(context);
      for (const auto& spec : table.KeySpecs()) {
        if (!absl::c_linear_search(_declared_keys, spec.key.field)) {
          table.VerifyKey(context, spec);
        }
      }
      table.AdoptAsWritten(context);
    }
    writes.CatchUpVerified(context, *_store);
    _floor = {};
  }

 private:
  std::vector<duckdb::idx_t> _declared_row_constraints;
  std::vector<irs::field_id> _declared_keys;
  const duckdb::AlterTableInfo& _info;
  std::shared_ptr<search::Store> _store;
  bool _has_key_constraint;
  std::vector<std::shared_ptr<const search::RowConstraint>> _constraints;
  search::CompactionClaims::FloorGuard _floor;
};

}  // namespace

duckdb::unique_ptr<duckdb::LogicalOperator> BindAlterConstraintOnSearchTable(
  duckdb::Binder& binder, const SearchTableEntry& table,
  duckdb::unique_ptr<duckdb::AlterTableInfo> info) {
  if (info->IsAddUniqueConstraint()) {
    binder.BindUniqueConstraint(
      *info->Cast<duckdb::AddConstraintInfo>().constraint, table.name,
      table.GetColumns());
  }
  auto new_constraints = NewConstraintsOf(table, *info);
  if (info->alter_table_type == duckdb::AlterTableType::ADD_CONSTRAINT) {
    auto& constraint = *info->Cast<duckdb::AddConstraintInfo>().constraint;
    if (constraint.type == duckdb::ConstraintType::CHECK) {
      AssignCheckName(table, constraint);
      new_constraints.constraints.front()->constraint_name =
        constraint.constraint_name;
    }
  }
  duckdb::BaseTableRef ref{duckdb::TableDescription{info->GetQualifiedName()}};
  auto scan = binder.Bind(static_cast<duckdb::TableRef&>(ref));
  duckdb::unique_ptr<duckdb::LogicalOperator> child;
  if (new_constraints.constraints.empty()) {
    child = duckdb::make_uniq<duckdb::LogicalEmptyResult>(std::move(scan.plan));
  } else {
    child = ViolationScanPlan(binder, table, new_constraints.constraints,
                              std::move(scan.plan));
  }
  auto alter = duckdb::make_uniq<duckdb::LogicalAlter>(
    duckdb::unique_ptr<duckdb::AlterInfo>{std::move(info)});
  alter->AddChild(std::move(child));
  return alter;
}

SereneDBSearchAlter::SereneDBSearchAlter(
  duckdb::PhysicalPlan& plan, duckdb::Catalog& catalog,
  duckdb::unique_ptr<duckdb::AlterInfo> info,
  duckdb::idx_t estimated_cardinality)
  : duckdb::PhysicalOperator(plan, duckdb::PhysicalOperatorType::EXTENSION,
                             {duckdb::LogicalType::BOOLEAN},
                             estimated_cardinality),
    _catalog{catalog},
    _info{std::move(info)} {}

duckdb::unique_ptr<duckdb::GlobalSinkState>
SereneDBSearchAlter::GetGlobalSinkState(duckdb::ClientContext& context) const {
  const auto& alter = _info->Cast<duckdb::AlterTableInfo>();
  const auto& table = TableToAlter(context, alter);
  table.Storage()->ClaimLayout(context, table.name.GetIdentifierName(),
                               search::TableChange::Layout);
  const auto new_constraints = NewConstraintsOf(table, alter);
  return duckdb::make_uniq<AlterGlobalState>(context, table, alter,
                                             new_constraints);
}

duckdb::SinkResultType SereneDBSearchAlter::Sink(
  duckdb::ExecutionContext&, duckdb::DataChunk& chunk,
  duckdb::OperatorSinkInput& input) const {
  if (chunk.size() != 0) {
    input.global_state.Cast<AlterGlobalState>().Violation(chunk);
  }
  return duckdb::SinkResultType::NEED_MORE_INPUT;
}

duckdb::SinkFinalizeType SereneDBSearchAlter::Finalize(
  duckdb::Pipeline&, duckdb::Event&, duckdb::ClientContext& context,
  duckdb::OperatorSinkFinalizeInput& input) const {
  _catalog.Alter(context, *_info);
  // Writers are not blocked: rows they commit after the scan's snapshot are
  // checked here and at the commit.
  input.global_state.Cast<AlterGlobalState>().VerifyRestConstraints(context);
  return duckdb::SinkFinalizeType::READY;
}

duckdb::SourceResultType SereneDBSearchAlter::GetDataInternal(
  duckdb::ExecutionContext&, duckdb::DataChunk&,
  duckdb::OperatorSourceInput&) const {
  return duckdb::SourceResultType::FINISHED;
}

}  // namespace sdb::connector
