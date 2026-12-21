#include "duckdb/optimizer/filter_pullup.hpp"

namespace duckdb {

LogicalOperatorPtr FilterPullup::PullupBothSide(LogicalOperatorPtr op) {
	FilterPullup left_pullup(context, true);
	FilterPullup right_pullup(context, true);
	op.write().children[0] = left_pullup.Rewrite(std::move(op.write().children[0]));
	op.write().children[1] = right_pullup.Rewrite(std::move(op.write().children[1]));

	// merging filter expressions
	for (idx_t i = 0; i < right_pullup.filters_expr_pullup.size(); ++i) {
		left_pullup.filters_expr_pullup.push_back(std::move(right_pullup.filters_expr_pullup[i]));
	}

	if (!left_pullup.filters_expr_pullup.empty()) {
		return GeneratePullupFilter(std::move(op), left_pullup.filters_expr_pullup);
	}
	return op;
}

} // namespace duckdb
