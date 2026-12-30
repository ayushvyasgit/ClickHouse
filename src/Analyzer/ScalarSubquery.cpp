#include <Analyzer/ScalarSubquery.h>

#include <Analyzer/ConstantNode.h>
#include <Analyzer/FunctionNode.h>
#include <Analyzer/HashUtils.h>
#include <Analyzer/QueryNode.h>
#include <Analyzer/TableNode.h>
#include <Analyzer/UnionNode.h>
#include <Analyzer/Utils.h>
#include <Planner/Utils.h>

#include <Access/EnabledQuota.h>
#include <Columns/ColumnNullable.h>
#include <Columns/ColumnTuple.h>
#include <Common/UnorderedSetWithMemoryTracking.h>
#include <Common/checkStackSize.h>
#include <Core/Settings.h>
#include <DataTypes/DataTypeCustomSimpleAggregateFunction.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypesNumber.h>
#include <Functions/IFunction.h>
#include <Functions/IFunctionAdaptors.h>
#include <Interpreters/Context.h>
#include <Interpreters/InterpreterSelectQueryAnalyzer.h>
#include <Interpreters/ProcessList.h>
#include <Interpreters/castColumn.h>
#include <Processors/Chunk.h>
#include <Processors/Executors/PullingAsyncPipelineExecutor.h>
#include <Processors/QueryPlan/BuildQueryPipelineSettings.h>
#include <Processors/QueryPlan/LimitStep.h>
#include <Processors/QueryPlan/Optimizations/QueryPlanOptimizationSettings.h>
#include <QueryPipeline/BlockIO.h>
#include <QueryPipeline/QueryPipelineBuilder.h>
#include <Storages/IStorage.h>

namespace DB
{

namespace ErrorCodes
{
    extern const int INCORRECT_RESULT_OF_SCALAR_SUBQUERY;
    extern const int LOGICAL_ERROR;
}

namespace Setting
{
    extern const SettingsUInt64 max_result_rows;
    extern const SettingsBool extremes;
    extern const SettingsUInt64 interactive_delay;
    extern const SettingsBool use_concurrency_control;
    extern const SettingsString implicit_table_at_top_level;
    extern const SettingsUInt64 use_structure_from_insertion_table_in_table_functions;
    extern const SettingsUInt64 allow_experimental_parallel_reading_from_replicas;
}

std::pair<QueryTreeNodePtr, ContextMutablePtr> prepareScalarSubquery(const QueryTreeNodePtr & subquery, const ContextPtr & context)
{
    auto subquery_context = Context::createCopy(context);

    Settings subquery_settings = context->getSettingsCopy();
    subquery_settings[Setting::max_result_rows] = 1;
    subquery_settings[Setting::extremes] = false;
    subquery_settings[Setting::implicit_table_at_top_level] = "";
    /// When execute `INSERT INTO t WITH ... SELECT ...`, it may lead to `Unknown columns`
    /// exception with this settings enabled(https://github.com/ClickHouse/ClickHouse/issues/52494).
    subquery_settings[Setting::use_structure_from_insertion_table_in_table_functions] = false;
    subquery_settings[Setting::allow_experimental_parallel_reading_from_replicas] = 0;
    subquery_context->setSettings(subquery_settings);

    auto query_tree = subquery->clone();
    /// Update context for the QueryTree, because apparently Planner would use this context.
    if (auto * new_query_node = query_tree->as<QueryNode>())
        new_query_node->getMutableContext() = subquery_context;
    if (auto * new_union_node = query_tree->as<UnionNode>())
        new_union_node->getMutableContext() = subquery_context;

    /// The Planner reads the context from every node, so parallel replicas must be disabled
    /// in nested QueryNode/UnionNode contexts too, not just on the top node. Same recursive
    /// walk as createLocalPlanForParallelReplicas.
    std::vector<IQueryTreeNode *> nodes_to_visit;
    for (const auto & child : query_tree->getChildren())
        if (child)
            nodes_to_visit.push_back(child.get());
    while (!nodes_to_visit.empty())
    {
        auto * current = nodes_to_visit.back();
        nodes_to_visit.pop_back();

        if (auto * nested_query_node = current->as<QueryNode>())
        {
            auto nested_context = Context::createCopy(nested_query_node->getContext());
            nested_context->setSetting("allow_experimental_parallel_reading_from_replicas", Field(0));
            nested_query_node->getMutableContext() = std::move(nested_context);
        }
        else if (auto * nested_union_node = current->as<UnionNode>())
        {
            auto nested_context = Context::createCopy(nested_union_node->getContext());
            nested_context->setSetting("allow_experimental_parallel_reading_from_replicas", Field(0));
            nested_union_node->getMutableContext() = std::move(nested_context);
        }

        for (const auto & child : current->getChildren())
            if (child)
                nodes_to_visit.push_back(child.get());
    }

    return {std::move(query_tree), std::move(subquery_context)};
}

void wrapScalarSubqueryResult(Block & block)
{
    block = materializeBlock(block);
    if (block.columns() == 1)
    {
        auto & column = block.getByPosition(0);
        /// Here we wrap type to nullable if we can.
        /// It is needed cause if subquery return no rows, it's result will be Null.
        /// In case of many columns, do not check it cause tuple can't be nullable.
        if (!canContainNull(*column.type) && removeLowCardinality(column.type)->canBeInsideNullable())
        {
            column.type = makeNullableOrLowCardinalityNullable(removeSimpleAggregateFunction(column.type));
            column.column = makeNullableOrLowCardinalityNullable(column.column);
        }
    }
    else
    {
        /** Make unique column names for tuple.
        *
        * Example: SELECT (SELECT 2 AS x, x)
        */
        makeUniqueColumnNamesInBlock(block);
        block = Block({{
                ColumnTuple::create(block.getColumns()),
                make_intrusive<DataTypeTuple>(block.getDataTypes(), block.getNames()),
                "tuple"
            }});
    }
}

Block executeScalarSubquery(
    InterpreterSelectQueryAnalyzer & interpreter,
    const ContextPtr & context,
    const ContextPtr & subquery_context,
    bool execute_for_exists,
    bool check_interactive_cancel)
{
    Block scalar_block;
    BlockIO io;
    auto & query_plan = interpreter.getQueryPlan();
    bool skip_execution_for_exists = false;

    /// A scalar subquery is executed during the analysis of the query, before the quotas of the query are checked,
    /// so an exhausted quota over profile events is checked here, before the subquery consumes any resources.
    /// The query plan has been built above, so `ignoreQuota` is known (e.g. for exempt tables in `system`).
    /// The query is then charged with what the subquery consumes even if it is exempt itself (see
    /// `QueryStatus::executed_non_exempt_scalar_subquery`).
    if (!interpreter.ignoreQuota())
    {
        if (auto quota = subquery_context->getQuota())
            quota->checkExceededProfileEvents(subquery_context->getNormalizedQueryHash());
        if (auto process_list_elem = subquery_context->getProcessListElement())
            process_list_elem->markNonExemptScalarSubqueryExecuted();
    }

    if (execute_for_exists)
    {
        if (optimizePlanForExists(query_plan, /*is_correlated=*/false))
            skip_execution_for_exists = true;
        else
        {
            auto limit_step = std::make_unique<LimitStep>(query_plan.getCurrentHeader(), 1, 0);
            query_plan.addStep(std::move(limit_step));
        }
    }

    if (!skip_execution_for_exists)
    {
        QueryPlanOptimizationSettings optimization_settings(subquery_context);
        BuildQueryPipelineSettings build_pipeline_settings(subquery_context);

        query_plan.setConcurrencyControl(subquery_context->getSettingsRef()[Setting::use_concurrency_control]);

        auto pipeline_builder = std::move(*query_plan.buildQueryPipeline(optimization_settings, build_pipeline_settings));

        io.pipeline = QueryPipelineBuilder::getPipeline(std::move(pipeline_builder));
        io.pipeline.setQuota(subquery_context->getQuota());
        io.pipeline.setNormalizedQueryHash(subquery_context->getNormalizedQueryHash());
    }

    std::optional<PullingAsyncPipelineExecutor> executor;
    Chunk chunk;

    if (!skip_execution_for_exists)
    {
        io.pipeline.setProgressCallback(context->getProgressCallback());
        io.pipeline.setProcessListElement(context->getProcessListElement());
        io.pipeline.setConcurrencyControl(context->getSettingsRef()[Setting::use_concurrency_control]);

        executor.emplace(io.pipeline);
        if (auto cancel_cb = check_interactive_cancel && context->hasQueryContext() ? context->getQueryContext()->getInteractiveCancelCallback() : nullptr)
            executor->setCancelCallback(std::move(cancel_cb), std::max(UInt64(100), context->getSettingsRef()[Setting::interactive_delay] / 1000));
        while (chunk.getNumRows() == 0 && executor->pull(chunk))
        {
        }
    }

    if (chunk.getNumRows() == 0)
    {
        DataTypePtr type;
        if (execute_for_exists)
            type = make_intrusive<DataTypeNullable>(make_intrusive<DataTypeUInt8>());
        else
        {
            const auto & sample_block = interpreter.getSampleBlock();
            auto types = sample_block->getDataTypes();
            if (types.size() != 1)
                types = {make_intrusive<DataTypeTuple>(types)};

            type = types[0];
            if (!canContainNull(*type))
            {
                if (!removeLowCardinality(type)->canBeInsideNullable())
                    throw Exception(ErrorCodes::INCORRECT_RESULT_OF_SCALAR_SUBQUERY,
                        "Scalar subquery returned empty result of type {} which cannot be Nullable",
                        type->getName());

                type = makeNullableOrLowCardinalityNullable(removeSimpleAggregateFunction(type));
            }
        }

        auto scalar_column = type->createColumn();
        if (skip_execution_for_exists)
            scalar_column->insert(1);
        else
            scalar_column->insert(Null());
        scalar_block.insert({std::move(scalar_column), type, (execute_for_exists ? "exists" : "null")});
    }
    else
    {
        if (chunk.getNumRows() != 1)
            throw Exception(ErrorCodes::INCORRECT_RESULT_OF_SCALAR_SUBQUERY, "Scalar subquery returned more than one row");

        Chunk tmp_chunk;
        while (tmp_chunk.getNumRows() == 0 && executor->pull(tmp_chunk))
        {
        }

        if (tmp_chunk.getNumRows() != 0)
            throw Exception(ErrorCodes::INCORRECT_RESULT_OF_SCALAR_SUBQUERY, "Scalar subquery returned more than one row");

        if (execute_for_exists)
        {
            auto type = make_intrusive<DataTypeNullable>(make_intrusive<DataTypeUInt8>());
            auto scalar_column = type->createColumn();
            scalar_column->insert(1);
            scalar_block.insert({std::move(scalar_column), type, "exists"});
        }
        else
        {
            /// Detach columns from the chunk so that the resulting block holds
            /// uniquely-owned columns. `wrapScalarSubqueryResult` calls
            /// `materializeBlock` (which goes through `IColumn::mutate` for
            /// `Const` / `LowCardinality` columns) and may construct a
            /// `ColumnTuple`, both of which require `use_count() == 1` for
            /// the inputs in debug/sanitizer builds.
            auto block = executor->getHeader().cloneWithColumns(chunk.detachColumns());
            wrapScalarSubqueryResult(block);
            scalar_block = std::move(block);
        }
    }

    return scalar_block;
}

namespace
{

/// It is never executed, see `createDeferredScalarSubquery`.
class FunctionDeferredScalarSubquery final : public IFunction
{
public:
    static constexpr auto name = "__deferredScalarSubquery";

    explicit FunctionDeferredScalarSubquery(DataTypePtr result_type_) : result_type(std::move(result_type_)) {}

    [[nodiscard]] String getName() const override { return name; }
    [[nodiscard]] size_t getNumberOfArguments() const override { return 1; }
    [[nodiscard]] bool isDeterministic() const override { return false; }
    [[nodiscard]] bool isSuitableForShortCircuitArgumentsExecution(const DataTypesWithConstInfo &) const override { return false; }
    [[nodiscard]] DataTypePtr getReturnTypeImpl(const DataTypes &) const override { return result_type; }

    [[nodiscard]] ColumnPtr executeImpl(const ColumnsWithTypeAndName &, const DataTypePtr &, size_t) const override
    {
        throw Exception(ErrorCodes::LOGICAL_ERROR, "A scalar subquery that reads the working table of a recursive CTE was not evaluated");
    }

private:
    DataTypePtr result_type;
};

using Storages = UnorderedSetWithMemoryTracking<const IStorage *>;

/// The subquery of a materialized CTE cannot read the working table, and the source expression of a constant is not executed.
bool canHaveDeferredScalarSubqueries(const IQueryTreeNode & node)
{
    return node.getNodeType() != QueryTreeNodeType::TABLE && node.getNodeType() != QueryTreeNodeType::CONSTANT;
}

template <typename Visitor>
void visitExecutedNodes(const IQueryTreeNode & root, Visitor && visitor)
{
    VectorWithMemoryTracking<const IQueryTreeNode *> nodes_to_visit{&root};
    UnorderedSetWithMemoryTracking<const IQueryTreeNode *> visited_nodes{&root};

    while (!nodes_to_visit.empty())
    {
        const auto * node = nodes_to_visit.back();
        nodes_to_visit.pop_back();

        visitor(*node);

        if (!canHaveDeferredScalarSubqueries(*node))
            continue;

        for (const auto & child : node->getChildren())
            if (child && visited_nodes.insert(child.get()).second)
                nodes_to_visit.push_back(child.get());
    }
}

Storages collectWorkingTablesOfRecursiveCTEs(const IQueryTreeNode & root)
{
    Storages result;
    visitExecutedNodes(root, [&](const IQueryTreeNode & node)
    {
        const auto * union_node = node.as<UnionNode>();
        if (!union_node || !union_node->hasRecursiveCTETable())
            return;

        const auto & recursive_cte_table = *union_node->getRecursiveCTETable();
        result.insert(recursive_cte_table.storage.get());
        if (recursive_cte_table.settled_storage)
            result.insert(recursive_cte_table.settled_storage.get());
    });
    return result;
}

class DeferredScalarSubqueriesEvaluator
{
public:
    DeferredScalarSubqueriesEvaluator(const IQueryTreeNode & query, const TemporaryTablesMapping & external_tables_)
        : nested_working_tables(collectWorkingTablesOfRecursiveCTEs(query))
        , external_tables(external_tables_)
    {
    }

    /// A subquery can have other deferred subqueries, so the inner ones are replaced first.
    void visitChildren(IQueryTreeNode & node)
    {
        checkStackSize();

        if (!canHaveDeferredScalarSubqueries(node) || !visited_nodes.insert(&node).second)
            return;

        for (auto & child : node.getChildren())
        {
            if (!child)
                continue;

            visitChildren(*child);

            if (isDeferredScalarSubquery(*child) && !readsNestedWorkingTable(*child))
            {
                /// Keep the replaced node alive, because `visited_nodes` has pointers to it and to its children.
                replaced_nodes.push_back(child);
                child = evaluate(child->as<const FunctionNode &>());
            }
        }
    }

private:
    bool readsNestedWorkingTable(const IQueryTreeNode & node) const
    {
        if (nested_working_tables.empty())
            return false;

        /// A recursive CTE inside of the subquery is evaluated together with the subquery.
        const auto own_working_tables = collectWorkingTablesOfRecursiveCTEs(node);

        bool result = false;
        visitExecutedNodes(node, [&](const IQueryTreeNode & current)
        {
            const auto * table_node = current.as<TableNode>();
            if (table_node && table_node->isRecursiveCTETable())
            {
                const auto * storage = table_node->getStorage().get();
                result |= nested_working_tables.contains(storage) && !own_working_tables.contains(storage);
            }
        });
        return result;
    }

    QueryTreeNodePtr evaluate(const FunctionNode & function_node)
    {
        const auto & subquery = function_node.getArguments().getNodes().at(0);
        const auto & result_type = function_node.getResultType();

        /// The same subquery has the same value everywhere in the step, also if it is not deterministic.
        auto [it, inserted] = scalars.try_emplace(QueryTreeNodePtrWithHashIgnoreAliases(subquery));
        if (inserted)
            it->second = execute(subquery);

        const auto & scalar = it->second.getByPosition(0);

        ColumnConstPtr column;
        if (scalar.column->isNullAt(0))
            column = result_type->createColumnConst(1, Null());
        else
            column = ConstantValue::wrapToColumnConst(castColumn(scalar, result_type));

        auto constant_node = std::make_shared<ConstantNode>(ConstantValue{std::move(column), result_type});
        constant_node->setAlias(function_node.getAlias());
        return constant_node;
    }

    Block execute(const QueryTreeNodePtr & subquery) const
    {
        const auto * query_node = subquery->as<QueryNode>();
        ContextPtr context = query_node ? query_node->getContext() : subquery->as<const UnionNode &>().getContext();

        auto [query_tree, subquery_context] = prepareScalarSubquery(subquery, context);
        for (const auto & [table_name, table_holder] : external_tables)
            subquery_context->addOrUpdateExternalTable(table_name, table_holder);

        /// The passes were applied to the subquery together with the whole query.
        SelectQueryOptions options(QueryProcessingStage::Complete, /*subquery_depth_=*/ 1, /*is_subquery_=*/ true);
        InterpreterSelectQueryAnalyzer interpreter(query_tree, subquery_context, options);
        return executeScalarSubquery(
            interpreter, context, subquery_context, /*execute_for_exists=*/ false, /*check_interactive_cancel=*/ false);
    }

    const Storages nested_working_tables;
    const TemporaryTablesMapping & external_tables;
    UnorderedSetWithMemoryTracking<const IQueryTreeNode *> visited_nodes;
    VectorWithMemoryTracking<QueryTreeNodePtr> replaced_nodes;
    QueryTreeNodePtrWithHashIgnoreAliasesMap<Block> scalars;
};

}

QueryTreeNodePtr createDeferredScalarSubquery(const QueryTreeNodePtr & subquery)
{
    const auto * query_node = subquery->as<QueryNode>();
    const auto projection_columns = query_node ? query_node->getProjectionColumns() : subquery->as<const UnionNode &>().computeProjectionColumns();

    Block value;
    for (const auto & column : projection_columns)
        value.insert({column.type->createColumn(), column.type, column.name});
    wrapScalarSubqueryResult(value);

    /// An empty result is `NULL` also for several columns, see `executeScalarSubquery`.
    auto result_type = value.getByPosition(0).type;
    if (!canContainNull(*result_type) && removeLowCardinality(result_type)->canBeInsideNullable())
        result_type = makeNullableOrLowCardinalityNullable(result_type);

    auto subquery_without_alias = subquery->clone();
    subquery_without_alias->removeAlias();

    auto function = std::make_shared<FunctionDeferredScalarSubquery>(result_type);
    auto function_node = std::make_shared<FunctionNode>(function->getName());
    function_node->getArguments().getNodes().push_back(std::move(subquery_without_alias));
    function_node->resolveAsFunction(
        std::make_shared<FunctionToFunctionBaseAdaptor>(std::move(function), DataTypes{result_type}, result_type));
    return function_node;
}

bool isDeferredScalarSubquery(const IQueryTreeNode & node)
{
    const auto * function_node = node.as<FunctionNode>();
    return function_node && function_node->getFunctionName() == FunctionDeferredScalarSubquery::name;
}

bool hasDeferredScalarSubqueries(const QueryTreeNodePtr & query)
{
    bool result = false;
    visitExecutedNodes(*query, [&](const IQueryTreeNode & node) { result |= isDeferredScalarSubquery(node); });
    return result;
}

QueryTreeNodePtr evaluateDeferredScalarSubqueries(const QueryTreeNodePtr & query, const TemporaryTablesMapping & external_tables)
{
    auto result = query->clone();
    DeferredScalarSubqueriesEvaluator(*result, external_tables).visitChildren(*result);
    return result;
}

}
