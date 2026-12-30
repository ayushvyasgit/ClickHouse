#pragma once

#include <Analyzer/IQueryTreeNode.h>
#include <Core/Block_fwd.h>
#include <Interpreters/Context_fwd.h>

#include <map>

namespace DB
{

class InterpreterSelectQueryAnalyzer;
struct TemporaryTableHolder;
using TemporaryTablesMapping = std::map<String, std::shared_ptr<TemporaryTableHolder>>;

/// Clones a scalar subquery and gives the clone, with all its nested queries, the contexts to execute it with.
/// Returns the clone and the context of its outermost query.
std::pair<QueryTreeNodePtr, ContextMutablePtr> prepareScalarSubquery(const QueryTreeNodePtr & subquery, const ContextPtr & context);

/// Converts the columns of a scalar subquery to the only column of its value:
/// it is `Nullable` if possible, because an empty result is `NULL`, and several columns become a `Tuple`.
void wrapScalarSubqueryResult(Block & block);

/// Executes a scalar subquery, or the subquery of `EXISTS`, and returns a block with one row and one column.
/// `check_interactive_cancel` is only for the analysis of a query. While the query is executed, the connection
/// with the client is used by the thread that executes it.
Block executeScalarSubquery(
    InterpreterSelectQueryAnalyzer & interpreter,
    const ContextPtr & context,
    const ContextPtr & subquery_context,
    bool execute_for_exists,
    bool check_interactive_cancel);

/** A scalar subquery is usually evaluated once, during the analysis of the query. That is not possible for a subquery that
  * reads the working table of a recursive CTE from its recursive member: the contents of the table are different in each step
  * of the recursion, and there are none during the analysis.
  *
  * The analyzer keeps such a subquery in the query tree as the argument of a marker function, which has the type of its value.
  * `RecursiveCTESource` replaces the marker functions by constants before it plans each step.
  */
QueryTreeNodePtr createDeferredScalarSubquery(const QueryTreeNodePtr & subquery);

/// Whether the node is a marker function created by `createDeferredScalarSubquery`.
bool isDeferredScalarSubquery(const IQueryTreeNode & node);

/// Whether the query has scalar subqueries that have to be evaluated by `evaluateDeferredScalarSubqueries`.
bool hasDeferredScalarSubqueries(const QueryTreeNodePtr & query);

/// Returns a clone of the query of a recursive CTE step, in which the deferred scalar subqueries are replaced by their values.
/// The subqueries that read the working table of a recursive CTE nested in the query stay: the steps of that CTE evaluate them.
/// `external_tables` are the temporary tables that the subqueries can send to remote servers.
QueryTreeNodePtr evaluateDeferredScalarSubqueries(const QueryTreeNodePtr & query, const TemporaryTablesMapping & external_tables);

}
