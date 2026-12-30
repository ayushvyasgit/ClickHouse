#include <Analyzer/Resolve/QueryAnalyzer.h>
#include <DataTypes/DataTypeString.h>
#include <Analyzer/Resolve/IdentifierResolveScope.h>
#include <Analyzer/ColumnNode.h>
#include <Analyzer/ConstantNode.h>
#include <Analyzer/QueryFoldedConstantsCache.h>
#include <Analyzer/QueryNode.h>
#include <Analyzer/QueryTreePassManager.h>
#include <Analyzer/ScalarSubquery.h>
#include <Analyzer/TableNode.h>
#include <Analyzer/UnionNode.h>
#include <Analyzer/Utils.h>
#include <Planner/Utils.h>

#include <Core/Settings.h>
#include <Columns/ColumnNullable.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <Functions/FunctionFactory.h>
#include <Interpreters/Context.h>
#include <Interpreters/InterpreterSelectQueryAnalyzer.h>
#include <Storages/IStorage.h>
#include <Common/ProfileEvents.h>
#include <Common/SipHash.h>

namespace ProfileEvents
{
    extern const Event ScalarSubqueriesGlobalCacheHit;
    extern const Event ScalarSubqueriesLocalCacheHit;
    extern const Event ScalarSubqueriesCacheMiss;
}

namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int BAD_ARGUMENTS;
    extern const int UNSUPPORTED_METHOD;
}

namespace Setting
{
    extern const SettingsBool enable_scalar_subquery_optimization;
}

namespace
{

bool subtreeHasViewSource(const IQueryTreeNode * node, const Context & context)
{
    if (!node)
        return false;

    if (const auto * table_node = node->as<TableNode>())
    {
        if (table_node->getStorageID().getFullNameNotQuoted() == context.getViewSource()->getStorageID().getFullNameNotQuoted())
            return true;
    }

    for (const auto & child : node->getChildren())
        if (subtreeHasViewSource(child.get(), context))
            return true;

    return false;
}

}

/// Evaluate scalar subquery and perform constant folding if scalar subquery does not have constant value
void QueryAnalyzer::evaluateScalarSubqueryIfNeeded(QueryTreeNodePtr & node, IdentifierResolveScope & scope, bool execute_for_exists)
{
    auto * query_node = node->as<QueryNode>();
    auto * union_node = node->as<UnionNode>();
    if (!query_node && !union_node)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "Node must have query or union type. Actual: {} {}",
            node->getNodeTypeName(),
            node->formatASTForErrorMessage());

    bool is_correlated_subquery = (query_node != nullptr && query_node->isCorrelated())
                                || (union_node != nullptr && union_node->isCorrelated());
    if (is_correlated_subquery)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot evaluate correlated scalar subquery");

    /// A scalar subquery is evaluated once, during analysis, while the tables of a recursive CTE whose recursive members are
    /// being resolved are still empty. Do not fold a constant that ignores the steps of the recursion.
    bool reads_recursive_cte_table = false;
    for (const auto & recursive_cte_table : recursive_cte_tables_in_resolve_process)
    {
        if (!isStorageUsedInTree(recursive_cte_table.storage, node.get()))
            continue;

        if (recursive_cte_table.is_keyed)
            throw Exception(ErrorCodes::UNSUPPORTED_METHOD,
                "Scalar subquery or EXISTS cannot read the table {} of a recursive CTE with USING KEY, "
                "because it is evaluated once before the recursion starts. Use a JOIN or IN instead. In scope {}",
                recursive_cte_table.name,
                scope.scope_node->formatASTForErrorMessage());

        if (table_function_arguments_in_resolve_process || parameterized_view_arguments_in_resolve_process)
            throw Exception(ErrorCodes::UNSUPPORTED_METHOD,
                "Scalar subquery in an argument of a table function or a parameterized view cannot read the recursive CTE {}, "
                "because the argument is evaluated once before the recursion starts. In scope {}",
                recursive_cte_table.name,
                scope.scope_node->formatASTForErrorMessage());

        reads_recursive_cte_table = true;
    }

    if (reads_recursive_cte_table && !early_short_circuit_type_inference_in_process)
    {
        if (execute_for_exists)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "EXISTS that reads a recursive CTE cannot be evaluated during the analysis");

        /// The subquery is evaluated in every step of the recursion.
        node = createDeferredScalarSubquery(node);
        return;
    }

    /// The subquery is executed now, so decide here whether its replaced tables read with parallel replicas.
    restoreReplacedTableStoragesIfNeeded(node);

    auto & context = scope.context;

    /// Scalar subqueries in table function or parameterized view arguments are executed even in
    /// only-analyze mode. The table function / view is resolved into a storage during analysis
    /// (its header is needed), so it requires real argument values rather than type-only
    /// placeholders. Otherwise a placeholder would be passed, e.g. an empty URL to `s3`:
    /// CREATE TABLE t ENGINE = MergeTree ORDER BY () AS
    /// WITH (SELECT path FROM table_with_paths) AS path SELECT * FROM s3(path, NOSIGN);
    /// or a default (empty) value substituted for a parameterized view parameter.
    /// Early short-circuit inference is different: it must never execute speculative work. If a
    /// table function or view needs the actual scalar value, resolution fails and the optimization
    /// falls back to the regular analyzer.
    const bool only_analyze_subquery = early_short_circuit_type_inference_in_process
        || (only_analyze
            && !table_function_arguments_in_resolve_process
            && !parameterized_view_arguments_in_resolve_process);

    if (early_short_circuit_type_inference_in_process && (execute_for_exists || !query_node))
    {
        /// Type-only analysis cannot validate scalar cardinality or determine the runtime value
        /// of EXISTS. Keep resolving the clone for its type, but prevent the early fold.
        early_short_circuit_type_inference_failed = true;
    }

    Block scalar_block;

    auto node_without_alias = node->clone();
    node_without_alias->removeAlias();

    QueryTreeNodePtrWithHash node_with_hash(node_without_alias);

    auto view_source = context->getViewSource();
    const bool reads_view_source = view_source && subtreeHasViewSource(node_without_alias.get(), *context);

    /// The same subquery has another value in a scope where `additional_table_filters` do not apply to the inserted block.
    if (reads_view_source && context->ignoresAdditionalTableFilters(*view_source))
    {
        SipHash hash;
        hash.update(node_with_hash.hash);
        hash.update("ignores additional_table_filters");
        node_with_hash.hash = getSipHash128AsPair(hash);
    }

    auto str_hash = DB::toString(node_with_hash.hash);

    bool can_use_global_scalars = !only_analyze_subquery && !reads_view_source;

    auto & scalars_cache = early_short_circuit_type_inference_in_process
        ? scalar_subquery_to_scalar_value_type_only
        : (can_use_global_scalars ? scalar_subquery_to_scalar_value_global : scalar_subquery_to_scalar_value_local);

    /// The types of the columns of the working table are not a part of the hash, and they change while they are being inferred.
    const bool can_use_scalars_cache = !reads_recursive_cte_table;

    if (can_use_scalars_cache && scalars_cache.contains(node_with_hash))
    {
        if (can_use_global_scalars)
            ProfileEvents::increment(ProfileEvents::ScalarSubqueriesGlobalCacheHit);
        else
            ProfileEvents::increment(ProfileEvents::ScalarSubqueriesLocalCacheHit);

        scalar_block = scalars_cache.at(node_with_hash);
    }
    else if (context->hasQueryContext() && can_use_global_scalars && context->getQueryContext()->hasComputedScalar(str_hash))
    {
        scalar_block = context->getQueryContext()->getScalar(str_hash);
        scalar_subquery_to_scalar_value_global.emplace(node_with_hash, scalar_block);
        ProfileEvents::increment(ProfileEvents::ScalarSubqueriesGlobalCacheHit);
    }
    else
    {
        ProfileEvents::increment(ProfileEvents::ScalarSubqueriesCacheMiss);
        auto [query_tree, subquery_context] = prepareScalarSubquery(node, context);

        auto options = SelectQueryOptions(QueryProcessingStage::Complete, scope.subquery_depth, true /*is_subquery*/);
        options.only_analyze = only_analyze_subquery;
        options.view_source_in_subqueries = view_source_in_subqueries;

        /// Scalar subqueries may reference materialized CTEs that haven't been populated yet.
        /// Force CTE materialization in the sub-plan so that the pipeline execution
        /// populates the CTE StorageMemory tables before the scalar subquery reads from them.
        /// This is analogous to addBuildSubqueriesForSetsStepIfNeeded using forceMaterializeCTE()
        /// for set subqueries that reference CTEs.
        options.forceMaterializeCTE();

        QueryTreePassManager query_tree_pass_manager(subquery_context);
        addQueryTreePasses(query_tree_pass_manager, options.only_analyze);
        query_tree_pass_manager.run(query_tree);

        /// The inner query of an ordinary view referenced by the view query reads the table itself,
        /// not the inserted block.
        if (auto storage = getViewSourceIfRead(subquery_context, view_source_in_subqueries))
            replaceStorageInQueryTree(query_tree, subquery_context, storage);
        auto interpreter = std::make_unique<InterpreterSelectQueryAnalyzer>(query_tree, subquery_context, options);

        if (only_analyze_subquery)
        {
            /// If query is only analyzed, then constants are not correct.
            scalar_block = *interpreter->getSampleBlock();
            for (auto & column : scalar_block)
            {
                if (column.column->empty())
                {
                    auto mut_col = column.column->cloneEmpty();
                    /// Not `NULL`: the placeholder is still evaluated in the enclosing expression, and
                    /// e.g. a cast to a non-Nullable type would throw. `Nothing` has no other value.
                    auto nested_type = removeNullable(removeLowCardinality(column.type));
                    if (isNothing(nested_type))
                        mut_col->insertDefault();
                    else
                        mut_col->insert(nested_type->getDefault());
                    column.column = std::move(mut_col);
                }
            }

            wrapScalarSubqueryResult(scalar_block);
        }
        else
        {
            scalar_block = executeScalarSubquery(
                *interpreter, context, subquery_context, execute_for_exists, /*check_interactive_cancel=*/ true);
        }

        if (can_use_scalars_cache)
            scalars_cache.emplace(node_with_hash, scalar_block);
        if (can_use_global_scalars && context->hasQueryContext())
            context->getQueryContext()->addScalar(str_hash, scalar_block);
    }

    const auto & scalar_column_with_type = scalar_block.safeGetByPosition(0);
    const auto & scalar_type = scalar_column_with_type.type;

    if (early_short_circuit_type_inference_in_process && !execute_for_exists)
    {
        /// During early short-circuit type inference the scalar value is intentionally not
        /// executed, so do not expose the arbitrary default from the sample block as a constant.
        /// A non-constant placeholder preserves the real type. Functions that require the actual
        /// constant value will reject it, causing the optimization to fall back to normal analysis.
        node = std::make_shared<ColumnNode>(
            NameAndTypePair{"_subquery_" + std::to_string(subquery_counter - 1), scalar_type},
            TableExpressionNodeWeakPtr{});
        return;
    }

    const auto * scalar_type_name = scalar_block.safeGetByPosition(0).type->getFamilyName();
    static const std::set<std::string_view> useless_literal_types = {"Array", "Tuple", "AggregateFunction", "Function", "Set", "LowCardinality"};
    auto * nearest_query_scope = scope.getNearestQueryScope();

    /// Always convert to literals when there is no query context, or when resolving a
    /// parameterized view argument (its value must fold to a literal to be matched against
    /// the view's query parameters, see `parameterized_view_arguments_in_resolve_process`).
    /// The EXISTS caller also requires a ConstantNode. In type-only analysis its sample value is
    /// only a placeholder; `early_short_circuit_type_inference_failed` prevents folding from it.
    if (execute_for_exists || !context->getSettingsRef()[Setting::enable_scalar_subquery_optimization]
        || !useless_literal_types.contains(scalar_type_name) || !context->hasQueryContext()
        || !nearest_query_scope || parameterized_view_arguments_in_resolve_process)
    {
        ConstantValue constant_value{ ConstantValue::wrapToColumnConst(scalar_column_with_type.column), scalar_type };
        auto constant_node = std::make_shared<ConstantNode>(constant_value, node);

        /// A scalar can be `now()` as much as a folded call can, see `QueryFoldedConstantsCache::recordSource`.
        if (const auto & folded_constants = context->getQueryFoldedConstantsCache(); folded_constants && node->hasOriginalAST())
            folded_constants->recordSource(*constant_value.getColumn(), *node->getOriginalAST(), *node);

        if (scalar_column_with_type.column->isNullAt(0))
        {
            node = buildCastFunction(constant_node, constant_node->getResultType(), context);
            node = std::make_shared<ConstantNode>(std::move(constant_value), node);
        }
        else
            node = std::move(constant_node);

        return;
    }

    auto & nearest_query_scope_query_node = nearest_query_scope->scope_node->as<QueryNode &>();
    auto & mutable_context = nearest_query_scope_query_node.getMutableContext();

    auto scalar_query_hash_string = DB::toString(node_with_hash.hash) + (only_analyze_subquery ? "_analyze" : "");

    if (mutable_context->hasQueryContext())
        mutable_context->getQueryContext()->addScalar(scalar_query_hash_string, scalar_block);

    mutable_context->addScalar(scalar_query_hash_string, scalar_block);

    std::string get_scalar_function_name = "__getScalar";

    auto scalar_query_hash_constant_node = std::make_shared<ConstantNode>(std::move(scalar_query_hash_string), make_intrusive<DataTypeString>());

    auto get_scalar_function_node = std::make_shared<FunctionNode>(get_scalar_function_name);
    get_scalar_function_node->getArguments().getNodes().push_back(std::move(scalar_query_hash_constant_node));

    auto get_scalar_function = FunctionFactory::instance().get(get_scalar_function_name, mutable_context);
    get_scalar_function_node->resolveAsFunction(get_scalar_function->build(get_scalar_function_node->getArgumentColumns()));

    node = std::move(get_scalar_function_node);
}

}
