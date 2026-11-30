#include <Common/UnorderedSetWithMemoryTracking.h>
#include <Common/VectorWithMemoryTracking.h>
#include <Core/Field.h>
#include <Core/NamesAndTypes.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/IDataType.h>
#include <Functions/IFunction.h>
#include <Interpreters/ExpressionActions.h>
#include <Storages/Statistics/Statistics.h>
#include <Storages/Statistics/StatisticsPartPruner.h>
#include <Storages/StorageInMemoryMetadata.h>

#include <map>
#include <unordered_set>

namespace DB
{

namespace
{

/// Range from min/max and a NULL count that covers every row. NULL sorts as +inf.
/// No NULLs: [min, max], or (-inf, +inf) when min/max are absent.
/// All NULLs: [+inf, +inf]. Some NULLs: [min, +inf], or nullopt without min/max.
/// nullopt: statistics are missing or corrupt, and the caller must not prune.
std::optional<Range> createRangeFromEstimate(const Estimate & estimate, bool is_nullable)
{
    if (estimate.rows_count == 0)
        return std::nullopt;

    const std::optional<UInt64> null_count = estimate.null_count_covers_all_rows ? estimate.estimated_null_count : std::nullopt;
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

        /// Some NULLs: keep the right bound at the NULL sentinel.
        return Range(min_value, true, POSITIVE_INFINITY, true);
    }

    /// No min/max: a known-zero NULL count is still (-inf, +inf), excluding the NULL sentinel.
    if (is_nullable && no_nulls)
        return Range::createWholeUniverseWithoutNull();

    return std::nullopt;
}

/// `<col>.null` (`UInt8`) from the parent NULL count. All-NULL is `[1, 255]`: a null-map byte only has to be non-zero.
std::optional<Range> createNullSubcolumnRangeFromEstimate(const Estimate & estimate)
{
    if (estimate.rows_count == 0 || !estimate.null_count_covers_all_rows
        || !estimate.estimated_null_count.has_value() || *estimate.estimated_null_count > estimate.rows_count)
        return std::nullopt;

    if (*estimate.estimated_null_count == 0)
        return Range(Field(UInt64(0)), true, Field(UInt64(0)), true);
    if (*estimate.estimated_null_count == estimate.rows_count)
        return Range(Field(UInt64(1)), true, Field(UInt64(255)), true);
    return std::nullopt;
}

/// Returns true when a column's statistics description can produce a numeric min/max range for
/// part pruning: an explicit `MinMax` statistic, or `Basic` on a numeric/temporal column.
/// Nullable non-numeric `Basic` statistics (NULL count only) are not sufficient on their own:
/// `LIKE '%x%'` on `Nullable(String)` cannot use that count, and treating it as prunable would
/// load per-part statistics with no chance to prune.
bool statisticsHasMinMaxForPartPruning(const ColumnStatisticsDescription & stats_desc)
{
    if (stats_desc.types_to_desc.contains(StatisticsType::MinMax))
        return true;
    if (stats_desc.types_to_desc.contains(StatisticsType::Basic))
        return removeLowCardinalityAndNullable(stats_desc.data_type)->isValueRepresentedByNumber();
    return false;
}

/// Virtual `<parent>.null` from `optimize_functions_to_subcolumns`. A real column `foo.null` wins.
/// A parent whose nested type has its own `null` subcolumn (`Nullable(JSON)`) is not a null map.
std::optional<String> tryResolveNullMapParent(const ColumnsDescription & columns, const String & name)
{
    static constexpr std::string_view suffix = ".null";
    if (!name.ends_with(suffix) || columns.tryGet(name))
        return std::nullopt;

    String parent = name.substr(0, name.size() - suffix.size());
    const auto * parent_col = columns.tryGet(parent);
    if (!parent_col || !isNullableOrLowCardinalityNullable(parent_col->type)
        || removeLowCardinalityAndNullable(parent_col->type)->hasSubcolumn("null"))
        return std::nullopt;
    return parent;
}

/// `Variant` and `Dynamic` can contain NULL, but `KeyCondition` has no contract for them as key
/// columns. NULL-count pruning of those types stays out of this pruner.
bool hasBasicStatsOnNullableType(const ColumnDescription & col)
{
    return col.statistics.types_to_desc.contains(StatisticsType::Basic)
        && isNullableOrLowCardinalityNullable(col.type);
}

/// True when all-NULL or no-NULL is not a trivial maybe, so the column can prune inside an `OR`.
bool respondsToNullCountWitness(const KeyCondition & key_condition, const DataTypePtr & type)
{
    const DataTypes types{type};
    const auto all_null = key_condition.checkInHyperrectangle(
        Hyperrectangle(1, Range(POSITIVE_INFINITY, true, POSITIVE_INFINITY, true)), types);
    const auto no_null = key_condition.checkInHyperrectangle(
        Hyperrectangle(1, Range::createWholeUniverseWithoutNull()), types);
    return !all_null.can_be_true || !all_null.can_be_false || !no_null.can_be_true || !no_null.can_be_false;
}

/// `<col>.null` is only ever checked as `[0, 0]` (no NULL), `[1, 255]` (all NULL), or the whole
/// universe. A one-column probe is not enough: `a > 5 AND (s.null != 0 OR b IS NOT NULL)` is a
/// trivial maybe on `s.null` alone, yet `[0, 0]` excludes a part once `b` is all NULL.
///
/// Keep the virtual key when some assignment of the other key atoms makes `can_be_true` false on
/// exactly one of those two ranges. Comparisons both ranges survive (`s.null <= 1`, `s.null != 2`)
/// and tautologies (`s.null != 0 OR NOT s.null`) have no such assignment, so they are not registered.
/// Other key atoms are treated as independently true or false. That over-approximates columns that
/// share a key, which can only keep a column that never prunes, never drop one that does.
bool nullSubcolumnSeparatesEstimates(const KeyCondition & key_condition, size_t null_column)
{
    const Range no_null(Field(UInt64(0)), true, Field(UInt64(0)), true);
    const Range all_null(Field(UInt64(1)), true, Field(UInt64(255)), true);

    /// Mask ids: 0 maybe, 1 true, 2 false. A pair of ids is `zero_mask * 3 + nonzero_mask`.
    auto maskId = [](const BoolMask & mask) -> uint8_t
    {
        if (!mask.can_be_true)
            return 2;
        return mask.can_be_false ? 0 : 1;
    };
    auto maskFromId = [](uint8_t id) -> BoolMask
    {
        if (id == 1)
            return {true, false};
        if (id == 2)
            return {false, true};
        return {true, true};
    };
    auto pairBit = [&](const BoolMask & zero, const BoolMask & nonzero)
    {
        return static_cast<uint16_t>(1u << (maskId(zero) * 3 + maskId(nonzero)));
    };

    auto rangeMask = [&](const KeyCondition::RPNElement & element, const Range & key_range) -> std::optional<BoolMask>
    {
        if (element.relaxed || !element.monotonic_functions_chain.empty())
            return std::nullopt;
        if (element.function != KeyCondition::RPNElement::FUNCTION_IN_RANGE
            && element.function != KeyCondition::RPNElement::FUNCTION_NOT_IN_RANGE)
            return std::nullopt;

        const bool intersects = element.range.intersectsRange(key_range);
        const bool contains = element.range.containsRange(key_range);
        BoolMask mask(intersects, !contains);
        if (element.function == KeyCondition::RPNElement::FUNCTION_NOT_IN_RANGE)
            mask = !mask;
        return mask;
    };

    auto referencesNullColumn = [&](const KeyCondition::RPNElement & element)
    {
        for (size_t column : element.key_columns)
            if (column == null_column)
                return true;
        return false;
    };

    const uint16_t free_bits = static_cast<uint16_t>(
        pairBit({true, false}, {true, false}) | pairBit({false, true}, {false, true}));
    const uint16_t maybe_bits = pairBit({true, true}, {true, true});

    auto combineBits = [&](uint16_t left, uint16_t right, bool is_and)
    {
        uint16_t out = 0;
        for (uint8_t i = 0; i < 9; ++i)
        {
            if ((left & (1u << i)) == 0)
                continue;
            for (uint8_t j = 0; j < 9; ++j)
            {
                if ((right & (1u << j)) == 0)
                    continue;
                const BoolMask left_zero = maskFromId(i / 3);
                const BoolMask right_zero = maskFromId(j / 3);
                const BoolMask left_nonzero = maskFromId(i % 3);
                const BoolMask right_nonzero = maskFromId(j % 3);
                const BoolMask zero = is_and ? (left_zero & right_zero) : (left_zero | right_zero);
                const BoolMask nonzero = is_and ? (left_nonzero & right_nonzero) : (left_nonzero | right_nonzero);
                out |= pairBit(zero, nonzero);
            }
        }
        return out;
    };

    auto invertBits = [&](uint16_t bits)
    {
        uint16_t out = 0;
        for (uint8_t i = 0; i < 9; ++i)
        {
            if ((bits & (1u << i)) == 0)
                continue;
            out |= pairBit(!maskFromId(i / 3), !maskFromId(i % 3));
        }
        return out;
    };

    VectorWithMemoryTracking<uint16_t> stack;
    auto pushAtom = [&](const KeyCondition::RPNElement & element) -> bool
    {
        using Function = KeyCondition::RPNElement::Function;
        if (element.function == Function::FUNCTION_UNKNOWN)
        {
            stack.push_back(maybe_bits);
            return true;
        }
        if (element.function == Function::ALWAYS_TRUE)
        {
            stack.push_back(pairBit({true, false}, {true, false}));
            return true;
        }
        if (element.function == Function::ALWAYS_FALSE)
        {
            stack.push_back(pairBit({false, true}, {false, true}));
            return true;
        }

        if (referencesNullColumn(element))
        {
            /// A set or tuple atom that also names another key is not interpreted here.
            if (element.key_columns.size() != 1)
                return false;
            const auto zero = rangeMask(element, no_null);
            const auto nonzero = rangeMask(element, all_null);
            if (!zero || !nonzero)
                return false;
            stack.push_back(pairBit(*zero, *nonzero));
            return true;
        }

        stack.push_back(free_bits);
        return true;
    };

    for (const auto & element : key_condition.getRPN())
    {
        using Function = KeyCondition::RPNElement::Function;
        if (element.function == Function::FUNCTION_ATOM_GROUP)
        {
            for (const auto & atom : element.group_atoms)
                if (referencesNullColumn(atom))
                    return true;
            stack.push_back(free_bits);
            continue;
        }
        if (element.function == Function::FUNCTION_NOT)
        {
            if (stack.empty())
                return true;
            stack.back() = invertBits(stack.back());
            continue;
        }
        if (element.function == Function::FUNCTION_AND || element.function == Function::FUNCTION_OR)
        {
            if (stack.size() < 2)
                return true;
            const uint16_t right = stack.back();
            stack.pop_back();
            stack.back() = combineBits(stack.back(), right, element.function == Function::FUNCTION_AND);
            continue;
        }
        if (!pushAtom(element))
            return true;
    }

    if (stack.size() != 1)
        return true;

    const uint16_t possible = stack.back();
    for (uint8_t id = 0; id < 9; ++id)
    {
        if ((possible & (1u << id)) == 0)
            continue;
        const bool zero_can_match = (id / 3) != 2;
        const bool nonzero_can_match = (id % 3) != 2;
        if (zero_can_match != nonzero_can_match)
            return true;
    }
    return false;
}

bool conditionCanMatchSomeRange(const KeyCondition & key_condition, const NamesAndTypesList & columns)
{
    Hyperrectangle hyperrectangle;
    DataTypes types;
    hyperrectangle.reserve(columns.size());
    types.reserve(columns.size());
    for (const auto & column : columns)
    {
        hyperrectangle.emplace_back(Range::createWholeUniverse());
        types.push_back(column.type);
    }
    return key_condition.checkInHyperrectangle(hyperrectangle, types).can_be_true;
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

    std::map<String, DataTypePtr> nullable_only_columns;

    for (const auto & name : filter_columns)
    {
        if (nan_unsafe_columns.contains(name))
            continue;

        if (const auto * col = columns.tryGet(name))
        {
            if (statisticsHasMinMaxForPartPruning(col->statistics))
                stats_column_name_to_type_map[col->name] = col->type;
            else if (hasBasicStatsOnNullableType(*col))
                nullable_only_columns[col->name] = col->type;
        }
        else if (auto parent = tryResolveNullMapParent(columns, name))
        {
            const auto * parent_col = columns.tryGet(*parent);
            if (parent_col && parent_col->statistics.types_to_desc.contains(StatisticsType::Basic))
            {
                stats_column_name_to_type_map[name] = std::make_shared<DataTypeUInt8>();
                null_subcolumn_to_parent.emplace(name, std::move(*parent));
            }
        }
    }

    for (const auto & [col_name, col_type] : nullable_only_columns)
    {
        NamesAndTypesList one_col;
        one_col.emplace_back(col_name, col_type);
        ActionsDAG actions_dag(one_col);
        auto expression = std::make_shared<ExpressionActions>(std::move(actions_dag));
        KeyCondition probe(
            filter_dag, context, one_col.getNames(), expression,
            /* single_point_ */ false, /* skip_analysis_ */ false, /* require_ready_sets_ */ true);
        probe.relaxAtomsOverNaNHidingColumns(one_col.getTypes());
        if (respondsToNullCountWitness(probe, col_type))
            stats_column_name_to_type_map[col_name] = col_type;
    }

    if (stats_column_name_to_type_map.empty())
        return;

    NamesAndTypesList all_columns;
    for (const auto & [col_name, col_type] : stats_column_name_to_type_map)
        all_columns.emplace_back(col_name, col_type);

    KeyCondition * key_condition = getKeyConditionForEstimates(all_columns, /*record_used_columns=*/ false);
    if (!key_condition)
    {
        stats_column_name_to_type_map.clear();
        null_subcolumn_to_parent.clear();
        return;
    }

    /// `f = nan AND s IS NULL` folds to a constant false. Reject every part, including parts that
    /// have no statistics on disk: an empty estimate list would otherwise match.
    if (key_condition->alwaysFalse() || !conditionCanMatchSomeRange(*key_condition, all_columns))
    {
        stats_column_name_to_type_map.clear();
        null_subcolumn_to_parent.clear();
        matches_nothing = true;
        useless = false;
        return;
    }

    /// Drop keys used only in an unprunable branch (`a.null OR u = 1`) so those statistics are not loaded.
    /// An empty `used_keys` list is a constant `can_be_true` tree. It is not unsatisfiable (that case
    /// returned above), so statistics cannot reject a part.
    const auto used_keys = key_condition->getDescription().used_keys;
    if (used_keys.empty())
    {
        stats_column_name_to_type_map.clear();
        null_subcolumn_to_parent.clear();
        return;
    }
    if (used_keys.size() < stats_column_name_to_type_map.size())
    {
        UnorderedSetWithMemoryTracking<String> used_set(used_keys.begin(), used_keys.end());
        std::erase_if(stats_column_name_to_type_map, [&](const auto & item) { return !used_set.contains(item.first); });
        std::erase_if(null_subcolumn_to_parent, [&](const auto & item) { return !used_set.contains(item.first); });
    }

    if (!null_subcolumn_to_parent.empty())
    {
        const auto & key_columns = key_condition->getKeyColumns();
        UnorderedSetWithMemoryTracking<String> virtual_keys;
        for (const auto & [name, _] : null_subcolumn_to_parent)
            virtual_keys.insert(name);

        std::erase_if(null_subcolumn_to_parent, [&](const auto & item)
        {
            const auto it = key_columns.find(item.first);
            /// A virtual key that is not part of this condition cannot prune.
            if (it == key_columns.end())
                return true;
            return !nullSubcolumnSeparatesEstimates(*key_condition, it->second);
        });
        std::erase_if(stats_column_name_to_type_map, [&](const auto & item)
        {
            return virtual_keys.contains(item.first) && !null_subcolumn_to_parent.contains(item.first);
        });
    }

    useless = stats_column_name_to_type_map.empty();
}

const String & StatisticsPartPruner::resolveParentColumn(const String & name) const
{
    auto it = null_subcolumn_to_parent.find(name);
    return it != null_subcolumn_to_parent.end() ? it->second : name;
}

NameSet StatisticsPartPruner::getRequiredColumns() const
{
    NameSet result;
    for (const auto & [col_name, _] : stats_column_name_to_type_map)
        result.insert(resolveParentColumn(col_name));
    return result;
}

KeyCondition * StatisticsPartPruner::getKeyConditionForEstimates(const NamesAndTypesList & columns, bool record_used_columns)
{
    const auto column_names = columns.getNames();

    auto [it, inserted] = key_condition_cache.try_emplace(column_names);
    if (inserted)
    {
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

        if (!new_key_condition->alwaysUnknownOrTrue())
            it->second.condition = std::move(new_key_condition);
    }

    auto * key_condition_ptr = it->second.condition.get();
    if (key_condition_ptr && record_used_columns && !it->second.used_columns_recorded)
    {
        for (size_t col_idx : key_condition_ptr->getUsedColumns())
        {
            if (col_idx < column_names.size())
                used_column_names.insert(resolveParentColumn(column_names[col_idx]));
        }
        it->second.used_columns_recorded = true;
    }

    return key_condition_ptr;
}

BoolMask StatisticsPartPruner::checkPartCanMatch(const Estimates & estimates)
{
    if (matches_nothing)
        return {false, true};

    NamesAndTypesList columns;
    for (const auto & [col_name, col_type] : stats_column_name_to_type_map)
    {
        if (estimates.contains(resolveParentColumn(col_name)))
            columns.emplace_back(col_name, col_type);
    }

    if (columns.empty())
        return {true, true};

    KeyCondition * key_condition = getKeyConditionForEstimates(columns);
    if (!key_condition)
        return {true, true};

    Hyperrectangle hyperrectangle;
    DataTypes types;
    hyperrectangle.reserve(columns.size());
    types.reserve(columns.size());

    for (const auto & [col_name, col_type] : columns)
    {
        const auto parent_it = null_subcolumn_to_parent.find(col_name);
        const bool is_null_subcolumn = parent_it != null_subcolumn_to_parent.end();
        const Estimate & estimate = estimates.at(is_null_subcolumn ? parent_it->second : col_name);

        auto range = is_null_subcolumn
            ? createNullSubcolumnRangeFromEstimate(estimate)
            : createRangeFromEstimate(estimate, isNullableOrLowCardinalityNullable(col_type));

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
