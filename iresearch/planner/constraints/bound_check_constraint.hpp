//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/constraints/bound_check_constraint.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "iresearch/common/unordered_set.hpp"
#include "iresearch/parser/constraints/check_constraint.hpp"
#include "iresearch/planner/bound_constraint.hpp"
#include "iresearch/planner/expression.hpp"
#include "iresearch/common/index_map.hpp"

namespace duckdb {

//! The CheckConstraint contains an expression that must evaluate to TRUE for
//! every row in a table
class BoundCheckConstraint : public BoundConstraint {
public:
	static constexpr const ConstraintType TYPE = ConstraintType::CHECK;

public:
	explicit BoundCheckConstraint(const CheckConstraint &source)
	    : BoundConstraint(ConstraintType::CHECK), source(source) {
	}
	explicit BoundCheckConstraint(unique_ptr<CheckConstraint> owned_source_p)
	    : BoundConstraint(ConstraintType::CHECK), owned_source(std::move(owned_source_p)), source(*owned_source) {
	}

	//! The expression
	unique_ptr<Expression> expression;
	//! The columns used by the CHECK constraint
	physical_index_set_t bound_columns;
	unique_ptr<CheckConstraint> owned_source;
	const CheckConstraint &source;

public:
	unique_ptr<BoundConstraint> Copy() const override {
		auto result =
		    owned_source
		        ? make_uniq<BoundCheckConstraint>(unique_ptr_cast<Constraint, CheckConstraint>(owned_source->Copy()))
		        : make_uniq<BoundCheckConstraint>(source);
		result->expression = expression->Copy();
		result->bound_columns = bound_columns;
		return std::move(result);
	}
};

} // namespace duckdb
