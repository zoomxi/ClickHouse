#include <Columns/ColumnConst.h>
#include <Common/MapWithMemoryTracking.h>
#include <Core/Field.h>
#include <Core/NamesAndTypes.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/IDataType.h>
#include <DataTypes/Serializations/SerializationArray.h>
#include <DataTypes/Serializations/SerializationNullable.h>
#include <DataTypes/Serializations/SerializationString.h>
#include <Functions/IFunction.h>
#include <Interpreters/ExpressionActions.h>
#include <Interpreters/extractStringValueFilters.h>
#include <Storages/Statistics/Statistics.h>
#include <Storages/Statistics/StatisticsPartPruner.h>
#include <Storages/StorageInMemoryMetadata.h>

#include <unordered_set>

namespace DB
{

namespace
{

/// Non-`Nullable` types whose column default (`''`, `[]`, `{}`) is the strict minimum of the domain
/// and safe for `KeyCondition` range pruning. `FixedString` is excluded here because `KeyCondition`
/// keeps over-length `String` constants (e.g. `'\0\0\0\0\0'` vs `FixedString(4)`) unstripped;
/// `empty`/`notEmpty` on `FixedString` is handled directly in `tryMatchDefaultAtom`.
bool hasDefaultCountDomainMinimum(const DataTypePtr & type)
{
    if (isNullableOrLowCardinalityNullable(type))
        return false;

    const WhichDataType which(removeLowCardinality(type));
    return which.isString() || which.isArray() || which.isMap();
}

Field getColumnDefaultField(const DataTypePtr & type)
{
    auto inner_type = removeLowCardinality(type);
    auto default_col = inner_type->createColumn();
    default_col->insertDefault();
    return (*default_col)[0];
}

/// Create a Range from statistics estimate for use in part pruning.
/// MinMax statistics now store typed Field values, so we can directly construct Range
/// without lossy Float64 conversions.
///
/// NULL and default-count handling:
/// - A Nullable column's NULL values sort at POSITIVE_INFINITY. When the NULL count is known
///   (`Basic` statistics on a nullable column), the range can be tightened:
///     - null_count == 0: no NULLs in the part, the right bound is the real max (or (-inf, +inf));
///     - null_count == rows_count: all-NULL part, represented by the [+inf, +inf] sentinel range;
///     - otherwise the right bound stays POSITIVE_INFINITY to cover possible NULLs.
/// - Non-`Nullable` `String`/`Array`/`Map` columns have no min/max, and their column default
///   (`''`, `[]`, `{}`) is the strict minimum of the domain:
///     - default_count == rows_count: singleton `[default, default]`;
///     - default_count == 0: open left-bounded `(default, +inf)`.
///
/// Returns std::nullopt when statistics are unavailable or corrupted,
/// causing the caller to fall back to a whole-universe Range (no pruning).
std::optional<Range> createRangeFromEstimate(const Estimate & estimate, const DataTypePtr & type)
{
    if (estimate.rows_count == 0)
        return std::nullopt;

    const bool is_nullable = isNullableOrLowCardinalityNullable(type);
    const std::optional<UInt64> & null_count = estimate.estimated_null_count;
    if (null_count.has_value() && *null_count > estimate.rows_count)
        return std::nullopt;

    if (is_nullable && null_count.has_value() && *null_count == estimate.rows_count)
        return Range(POSITIVE_INFINITY, true, POSITIVE_INFINITY, true);

    const bool no_nulls = !is_nullable || (null_count.has_value() && *null_count == 0);

    if (estimate.estimated_min.has_value() && estimate.estimated_max.has_value())
    {
        const Field & min_value = estimate.estimated_min.value();
        const Field & max_value = estimate.estimated_max.value();

        /// min > max is a legacy sentinel pair or corrupted statistics.
        if (min_value > max_value)
            return std::nullopt;

        if (no_nulls)
            return Range(min_value, true, max_value, true);

        /// Nullable column that may contain NULLs: keep the right bound at the NULL sentinel.
        return Range(min_value, true, POSITIVE_INFINITY, true);
    }

    /// No min/max (non-numeric type like String/Array/Tuple/Map): a known-zero NULL count
    /// still excludes the NULL sentinel.
    if (is_nullable && no_nulls)
        return Range::createWholeUniverseWithoutNull();

    if (!is_nullable && hasDefaultCountDomainMinimum(type) && estimate.estimated_default_count.has_value()
        && *estimate.estimated_default_count <= estimate.rows_count)
    {
        const UInt64 default_count = *estimate.estimated_default_count;
        if (default_count == estimate.rows_count)
            return Range(getColumnDefaultField(type));
        if (default_count == 0)
            return Range::createLeftBounded(getColumnDefaultField(type), /*left_included=*/ false);
    }

    return std::nullopt;
}

/// Returns true when a column's statistics description can produce a numeric min/max range for
/// part pruning: an explicit `MinMax` statistic, or `Basic` on a numeric/temporal column.
/// Count-only `Basic` statistics (NULL count or default count without min/max) are not sufficient
/// on their own: predicates like `LIKE '%'` cannot use them, and treating them as prunable would
/// load per-part statistics with no chance to prune.
bool statisticsHasMinMaxForPartPruning(const ColumnStatisticsDescription & stats_desc)
{
    if (stats_desc.types_to_desc.contains(StatisticsType::MinMax))
        return true;
    if (stats_desc.types_to_desc.contains(StatisticsType::Basic))
        return removeLowCardinalityAndNullable(stats_desc.data_type)->isValueRepresentedByNumber();
    return false;
}

enum class VirtualSubcolumnKind
{
    NullMap,
    Size,
};

struct VirtualSubcolumn
{
    String parent_name;
    VirtualSubcolumnKind kind;
};

/// Resolve top-level virtual subcolumns produced by `optimize_functions_to_subcolumns`:
/// `<parent>.null` (`Nullable`), `<parent>.size` (`String`), or `<parent>.size0` (`Array`/`Map`).
/// Physical columns with those names and nested subcolumns (such as `Nullable(JSON).null`
/// or `Array(Array(T)).size1`) are rejected via `ColumnsDescription::tryGetColumnOrSubcolumn`
/// and `IDataType::tryGetSubcolumnInfo`.
std::optional<VirtualSubcolumn> tryResolveVirtualSubcolumn(const ColumnsDescription & columns, const ActionsDAG::Node & input)
{
    if (input.type != ActionsDAG::ActionType::INPUT || !input.result_type)
        return std::nullopt;

    auto resolved = columns.tryGetColumnOrSubcolumn(GetColumnsOptions::All, input.result_name);
    if (!resolved || !resolved->isSubcolumn())
        return std::nullopt;

    const String & parent = resolved->getNameInStorage();
    if (!columns.hasPhysical(parent))
        return std::nullopt;

    const auto & parent_type = resolved->getTypeInStorage();
    auto info = parent_type->tryGetSubcolumnInfo(resolved->getSubcolumnName());
    if (!info || info->substreams_path.size() != 1)
        return std::nullopt;

    const auto & path = info->substreams_path;
    if (WhichDataType(input.result_type).isUInt8()
        && isNullableOrLowCardinalityNullable(parent_type)
        && SerializationNullable::isNullMapSubcolumn(path))
        return VirtualSubcolumn{parent, VirtualSubcolumnKind::NullMap};

    if (WhichDataType(input.result_type).isUInt64()
        && ((isString(parent_type) && SerializationString::isStringSizesSubcolumn(path))
            || ((isArray(parent_type) || isMap(parent_type)) && SerializationArray::isArraySizesSubcolumn(path))))
        return VirtualSubcolumn{parent, VirtualSubcolumnKind::Size};

    return std::nullopt;
}

void checkCountOnlyWitness(
    const KeyCondition & key_condition,
    const DataTypePtr & type,
    bool & rejects_all_default,
    bool & rejects_no_default)
{
    const DataTypes types{type};
    if (isNullableOrLowCardinalityNullable(type))
    {
        rejects_all_default = !key_condition.checkInHyperrectangle(
            Hyperrectangle(1, Range(POSITIVE_INFINITY, true, POSITIVE_INFINITY, true)), types).can_be_true;
        rejects_no_default = !key_condition.checkInHyperrectangle(
            Hyperrectangle(1, Range::createWholeUniverseWithoutNull()), types).can_be_true;
        return;
    }

    const Field default_field = getColumnDefaultField(type);
    rejects_all_default = !key_condition.checkInHyperrectangle(
        Hyperrectangle(1, Range(default_field)), types).can_be_true;
    rejects_no_default = !key_condition.checkInHyperrectangle(
        Hyperrectangle(1, Range::createLeftBounded(default_field, /*left_included=*/ false)), types).can_be_true;
}

bool isConstantZero(const ActionsDAG::Node & node)
{
    return node.type == ActionsDAG::ActionType::COLUMN && node.column && node.result_type
        && isInteger(removeLowCardinality(node.result_type))
        && node.column->isDefaultAt(0);
}

/// Match a single conjunction atom that `KeyCondition` cannot analyze on the parent column:
/// virtual subcolumns produced by `optimize_functions_to_subcolumns` (`.null`, `.size`, `.size0`)
/// and `empty`/`notEmpty` on `FixedString`/`Array`/`Map` (`KeyCondition` handles `String` directly).
std::optional<StatisticsPartPruner::DefaultPredicate> tryMatchDefaultAtom(
    const ActionsDAG::Node & node, const ColumnsDescription & columns)
{
    auto make_if_has_basic_stats = [&](const String & col_name, bool matches_default)
        -> std::optional<StatisticsPartPruner::DefaultPredicate>
    {
        const auto * col = columns.tryGet(col_name);
        if (!col || !col->statistics.types_to_desc.contains(StatisticsType::Basic))
            return std::nullopt;
        return StatisticsPartPruner::DefaultPredicate{col_name, matches_default};
    };

    if (node.type == ActionsDAG::ActionType::INPUT)
    {
        if (auto subcol = tryResolveVirtualSubcolumn(columns, node); subcol && subcol->kind == VirtualSubcolumnKind::NullMap)
            return make_if_has_basic_stats(subcol->parent_name, /*matches_default=*/ true);
        return std::nullopt;
    }

    if (node.type != ActionsDAG::ActionType::FUNCTION || !node.function_base)
        return std::nullopt;

    const auto & name = node.function_base->getName();
    if (node.children.size() == 1)
    {
        const auto & arg = *node.children.front();
        if (name == "not")
        {
            if (auto subcol = tryResolveVirtualSubcolumn(columns, arg); subcol && subcol->kind == VirtualSubcolumnKind::NullMap)
                return make_if_has_basic_stats(subcol->parent_name, /*matches_default=*/ false);
            return std::nullopt;
        }

        if ((name == "empty" || name == "notEmpty") && arg.type == ActionsDAG::ActionType::INPUT)
        {
            const auto * col = columns.tryGet(arg.result_name);
            if (col && columns.hasPhysical(col->name)
                && col->statistics.types_to_desc.contains(StatisticsType::Basic)
                && !isNullableOrLowCardinalityNullable(col->type)
                && arg.result_type && arg.result_type->equals(*col->type))
            {
                const WhichDataType which(removeLowCardinality(col->type));
                if (which.isFixedString() || which.isArray() || which.isMap())
                    return StatisticsPartPruner::DefaultPredicate{col->name, name == "empty"};
            }
        }
        return std::nullopt;
    }

    if (node.children.size() != 2)
        return std::nullopt;

    const auto * lhs = node.children[0];
    const auto * rhs = node.children[1];
    const ActionsDAG::Node * input = nullptr;
    if (lhs->type == ActionsDAG::ActionType::INPUT && isConstantZero(*rhs))
    {
        if (name == "equals" || name == "notEquals" || name == "greater")
            input = lhs;
    }
    else if (rhs->type == ActionsDAG::ActionType::INPUT && isConstantZero(*lhs))
    {
        if (name == "equals" || name == "notEquals" || name == "less")
            input = rhs;
    }

    if (!input)
        return std::nullopt;

    auto subcol = tryResolveVirtualSubcolumn(columns, *input);
    if (!subcol)
        return std::nullopt;

    if (subcol->kind == VirtualSubcolumnKind::NullMap)
    {
        if (name == "equals" || name == "notEquals")
            return make_if_has_basic_stats(subcol->parent_name, name == "notEquals");
        return std::nullopt;
    }

    /// `<col>.size` / `<col>.size0`: `= 0` matches default; `!= 0` and `> 0` reject default.
    return make_if_has_basic_stats(subcol->parent_name, name == "equals");
}

void collectDefaultPredicates(
    const ActionsDAG::Node & predicate,
    const ColumnsDescription & columns,
    VectorWithMemoryTracking<StatisticsPartPruner::DefaultPredicate> & out)
{
    for (const auto * atom : ActionsDAG::extractConjunctionAtoms(&predicate))
    {
        if (auto pred = tryMatchDefaultAtom(*atom, columns))
            out.push_back(std::move(*pred));
    }
}

/// Functions that negate a comparison, i.e. can be `true` for a `NaN` operand. `NaN` never
/// satisfies a plain comparison (`NaN < c`, `NaN = c`, ... are all `false`), so only a negation can
/// make a floating-point predicate `true` for `NaN`. These are exactly the negating entries of
/// `KeyCondition::atom_map` that produce a prunable `NOT_IN_RANGE` / `NOT_IN_SET` atom (`notLike`
/// and `notEmpty` are omitted: they apply only to String/Array, never to a floating-point column).
bool isNegatingFunction(std::string_view name)
{
    return name == "not"
        || name == "notEquals"
        || name == "notIn"
        || name == "globalNotIn"
        || name == "notNullIn"
        || name == "globalNotNullIn";
}

bool isFloatingPointColumn(const DataTypePtr & type)
{
    return type && isFloat(removeLowCardinalityAndNullable(type));
}

/// Collect floating-point columns that appear anywhere beneath a negating function in the original
/// (non-inverted) filter tree.
///
/// `MinMax`/`Basic` statistics compute min/max via `IColumn::getExtremes`, which deliberately skips
/// `NaN`. So the stored range excludes `NaN`, yet `NaN` sorts after `+inf` and satisfies negated
/// predicates such as `NOT (f < c)` or `f <> c`. Pruning a part by that range would then drop rows
/// that actually match. Statistics-based pruning is therefore disabled for such columns; the range
/// analysis stays sound for a plain comparison, where `NaN` cannot match anyway.
///
/// A positive `IN` also matches `NaN` (`SELECT nan IN (nan)` is `1`), but it needs no exclusion
/// here: the estimates are checked through a `KeyCondition` built with `require_ready_sets`, and
/// `KeyCondition::tryPrepareSetIndexForIn` declines a set atom whose elements contain a `NaN`, so
/// such a predicate becomes unknown for every range-based check at once. Excluding the column
/// instead would also forgo pruning for the common `NaN`-free set.
///
/// The traversal is intentionally conservative: once under a negation it stays under it for the whole
/// subtree, so a column may be excluded even where an even number of negations would cancel out.
/// Excluding a column only forgoes a pruning opportunity, never correctness.
void collectFloatColumnsUnderNegation(
    const ActionsDAG::Node & node,
    bool under_negation,
    NameSet & unsafe_columns,
    std::unordered_set<const ActionsDAG::Node *> & visited_under_negation,
    std::unordered_set<const ActionsDAG::Node *> & visited)
{
    auto & visited_set = under_negation ? visited_under_negation : visited;
    if (!visited_set.insert(&node).second)
        return;

    if (under_negation
        && node.type == ActionsDAG::ActionType::INPUT
        && isFloatingPointColumn(node.result_type))
    {
        unsafe_columns.insert(node.result_name);
    }

    const bool child_under_negation = under_negation
        || (node.type == ActionsDAG::ActionType::FUNCTION && node.function_base
            && isNegatingFunction(node.function_base->getName()));

    for (const auto * child : node.children)
        collectFloatColumnsUnderNegation(*child, child_under_negation, unsafe_columns, visited_under_negation, visited);
}

} /// anonymous namespace

StatisticsPartPruner::StatisticsPartPruner(const StorageMetadataPtr & metadata_, const ActionsDAG::Node & filter_node_, ContextPtr context_)
    : filter_dag(&filter_node_, context_, /* boolean_context */ true)
    , context(context_)
{
    if (!metadata_ || !filter_dag.dag)
        return;

    const auto & columns = metadata_->getColumns();
    Names filter_columns = filter_dag.dag->getRequiredColumnsNames();

    /// Floating-point columns that a negated predicate (`NOT (f < c)`, `f <> c`, `f NOT IN (...)`)
    /// could match via `NaN`. Their min/max statistics exclude `NaN`, so pruning them is unsound.
    NameSet nan_unsafe_columns;
    {
        std::unordered_set<const ActionsDAG::Node *> visited_under_negation;
        std::unordered_set<const ActionsDAG::Node *> visited;
        collectFloatColumnsUnderNegation(filter_node_, /*under_negation=*/ false, nan_unsafe_columns, visited_under_negation, visited);
    }

    MapWithMemoryTracking<String, DataTypePtr> count_only_columns;

    for (const auto & name : filter_columns)
    {
        if (nan_unsafe_columns.contains(name))
            continue;

        if (const auto * col = columns.tryGet(name))
        {
            if (statisticsHasMinMaxForPartPruning(col->statistics))
            {
                stats_column_name_to_type_map[col->name] = col->type;
                useless = false;
            }
            else if (col->statistics.types_to_desc.contains(StatisticsType::Basic)
                && (isNullableOrLowCardinalityNullable(col->type) || hasDefaultCountDomainMinimum(col->type)))
            {
                count_only_columns[col->name] = col->type;
            }
        }
    }

    collectDefaultPredicates(*filter_dag.predicate, columns, default_predicates);
    if (!default_predicates.empty())
        useless = false;

    /// Keep a count-only column only when it can exclude all-default or no-default parts by itself.
    for (const auto & [col_name, col_type] : count_only_columns)
    {
        NamesAndTypesList one_col;
        one_col.emplace_back(col_name, col_type);
        KeyCondition * key_condition = getKeyConditionForEstimates(one_col, /*record_used_columns=*/ false);

        bool rejects_all_default = false;
        bool rejects_no_default = false;
        if (key_condition)
            checkCountOnlyWitness(*key_condition, col_type, rejects_all_default, rejects_no_default);

        if (rejects_all_default || rejects_no_default)
        {
            stats_column_name_to_type_map[col_name] = col_type;
            useless = false;
        }

        /// For non-prefix `String` predicates (`LIKE '%x%'`, `endsWith`, `position`) that `KeyCondition`
        /// does not narrow, fall back to `filterRejectsEmptyString` to prune all-empty parts.
        if (!rejects_all_default && isString(col_type) && filterRejectsEmptyString(*filter_dag.dag, col_name))
        {
            default_predicates.push_back({col_name, /*matches_default=*/ false});
            useless = false;
        }
    }
}

NameSet StatisticsPartPruner::getRequiredColumns() const
{
    NameSet result;
    for (const auto & [col_name, _] : stats_column_name_to_type_map)
        result.insert(col_name);
    for (const auto & pred : default_predicates)
        result.insert(pred.column_name);
    return result;
}

KeyCondition * StatisticsPartPruner::getKeyConditionForEstimates(const NamesAndTypesList & columns, bool record_used_columns)
{
    const auto column_names = columns.getNames();

    auto record_columns = [&](const KeyCondition * key_condition_ptr)
    {
        if (!record_used_columns || !key_condition_ptr)
            return;
        for (size_t col_idx : key_condition_ptr->getUsedColumns())
        {
            if (col_idx < column_names.size())
                used_column_names.insert(column_names[col_idx]);
        }
    };

    auto it = key_condition_cache.find(column_names);
    if (it != key_condition_cache.end())
    {
        record_columns(it->second.get());
        return it->second.get();
    }

    ActionsDAG actions_dag(columns);
    auto expression = std::make_shared<ExpressionActions>(std::move(actions_dag));

    /// Pruning estimates must not run a query pipeline: only state that is already computed may be
    /// read here.
    auto new_key_condition = std::make_unique<KeyCondition>(
        filter_dag, context, column_names, expression,
        /* single_point_ */ false, /* skip_analysis_ */ false, /* require_ready_sets_ */ true);

    /// A statistic's min/max is aggregated the same way `getExtremes` is, so it skips NaN.
    /// Must run before `alwaysUnknownOrTrue()`, whose verdict this can change.
    new_key_condition->relaxAtomsOverNaNHidingColumns(columns.getTypes());

    if (new_key_condition->alwaysUnknownOrTrue())
    {
        key_condition_cache[column_names] = nullptr;
        return nullptr;
    }

    auto & cached_key_condition = key_condition_cache[column_names];
    cached_key_condition = std::move(new_key_condition);
    auto * key_condition_ptr = cached_key_condition.get();

    record_columns(key_condition_ptr);
    return key_condition_ptr;
}

BoolMask StatisticsPartPruner::checkPartCanMatch(const Estimates & estimates)
{
    for (const auto & pred : default_predicates)
    {
        auto est_it = estimates.find(pred.column_name);
        if (est_it == estimates.end())
            continue;

        const Estimate & estimate = est_it->second;
        if (!estimate.estimated_default_count.has_value() || estimate.rows_count == 0
            || *estimate.estimated_default_count > estimate.rows_count)
            continue;

        if ((pred.matches_default && *estimate.estimated_default_count == 0)
            || (!pred.matches_default && *estimate.estimated_default_count == estimate.rows_count))
        {
            used_column_names.insert(pred.column_name);
            return {false, true};
        }
    }

    /// Use only columns that are both in filter and have estimates
    NamesAndTypesList columns;
    for (const auto & [col_name, col_type] : stats_column_name_to_type_map)
    {
        if (estimates.contains(col_name))
            columns.emplace_back(col_name, col_type);
    }

    if (columns.empty())
        return {true, true};

    KeyCondition * key_condition = getKeyConditionForEstimates(columns);
    if (!key_condition)
        return {true, true};

    Hyperrectangle hyperrectangle;
    DataTypes types;

    for (const auto & [col_name, col_type] : columns)
    {
        auto range = createRangeFromEstimate(estimates.at(col_name), col_type);

        if (range.has_value())
            hyperrectangle.push_back(std::move(*range));
        else if (isNullableOrLowCardinalityNullable(col_type))
            hyperrectangle.emplace_back(Range::createWholeUniverse());
        else
            hyperrectangle.emplace_back(Range::createWholeUniverseWithoutNull());
        types.push_back(col_type);
    }

    return key_condition->checkInHyperrectangle(hyperrectangle, types);
}

}
