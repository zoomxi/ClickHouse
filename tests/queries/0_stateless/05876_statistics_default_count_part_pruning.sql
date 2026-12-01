-- Part pruning with `basic` statistics `default_count` on non-`Nullable` columns.

SET enable_parallel_replicas = 0;
SET min_marks_per_part_to_load_statistics = 0;
SET allow_statistics = 1;
SET use_statistics_for_part_pruning = 1;
SET materialize_statistics_on_insert = 1;
SET optimize_trivial_count_with_sparsity_filter = 0;

DROP TABLE IF EXISTS test_default_count_str;
CREATE TABLE test_default_count_str
(
    bucket UInt8,
    payload UInt64,
    s String STATISTICS(basic)
)
ENGINE = MergeTree
PARTITION BY bucket
ORDER BY tuple()
SETTINGS auto_statistics_types = '', string_serialization_version = 'with_size_stream';

INSERT INTO test_default_count_str VALUES (0, 1, ''), (0, 2, '');
INSERT INTO test_default_count_str VALUES (1, 10, 'a'), (1, 20, 'b');
INSERT INTO test_default_count_str VALUES (2, 100, 'err'), (2, 200, 'error');
INSERT INTO test_default_count_str VALUES (3, 1000, ''), (3, 2000, 'warn');

SELECT 'String size subcolumn';
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/4%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s = '' SETTINGS optimize_functions_to_subcolumns = 1, optimize_empty_string_comparisons = 1);
SELECT sum(payload) FROM test_default_count_str WHERE s = '' SETTINGS optimize_functions_to_subcolumns = 1, optimize_empty_string_comparisons = 1;

SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 3/4%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE length(s) > 0 SETTINGS optimize_functions_to_subcolumns = 1);
SELECT sum(payload) FROM test_default_count_str WHERE length(s) > 0 SETTINGS optimize_functions_to_subcolumns = 1;

SELECT 'String KeyCondition and filterRejectsEmptyString';
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/4%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s = '' SETTINGS optimize_functions_to_subcolumns = 0, optimize_empty_string_comparisons = 0);
SELECT sum(payload) FROM test_default_count_str WHERE s = '' SETTINGS optimize_functions_to_subcolumns = 0, optimize_empty_string_comparisons = 0;

SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 3/4%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s != '' SETTINGS optimize_functions_to_subcolumns = 0, optimize_empty_string_comparisons = 0);
SELECT sum(payload) FROM test_default_count_str WHERE s != '' SETTINGS optimize_functions_to_subcolumns = 0, optimize_empty_string_comparisons = 0;

SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 3/4%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s IN ('a', 'err'));
SELECT sum(payload) FROM test_default_count_str WHERE s IN ('a', 'err');

SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 3/4%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s LIKE '%er%');
SELECT sum(payload) FROM test_default_count_str WHERE s LIKE '%er%';

SELECT 'String predicates that cannot prune';
SELECT countIf(explain LIKE '%Statistics%') = 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s != 'err');
SELECT countIf(explain LIKE '%Statistics%') = 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s LIKE '%');
-- `'\0'` is equal to `toFixedString('', 4)` in SQL while `isDefaultAt` is false on `String('\0')`.
SELECT countIf(explain LIKE '%Statistics%') = 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_str WHERE s = toFixedString('', 4));

DROP TABLE test_default_count_str;

DROP TABLE IF EXISTS test_default_count_types;
CREATE TABLE test_default_count_types
(
    bucket UInt8,
    payload UInt64,
    lc LowCardinality(String) STATISTICS(basic),
    fs FixedString(4) STATISTICS(basic),
    arr Array(Int32) STATISTICS(basic),
    m Map(String, UInt64) STATISTICS(basic)
)
ENGINE = MergeTree
PARTITION BY bucket
ORDER BY tuple()
SETTINGS auto_statistics_types = '';

INSERT INTO test_default_count_types VALUES
    (0, 1, '', '\0\0\0\0', [], map()),
    (0, 2, '', '\0\0\0\0', [], map());
INSERT INTO test_default_count_types VALUES
    (1, 10, 'foo', 'abcd', [1, 2], map('k', 1)),
    (1, 20, 'bar', 'efgh', [3], map('k', 2));
INSERT INTO test_default_count_types VALUES
    (2, 100, '', '\0\0\0\0', [], map()),
    (2, 200, 'baz', 'zzzz', [9], map('z', 9));

SELECT 'LowCardinality(String)';
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE lc = '');
SELECT sum(payload) FROM test_default_count_types WHERE lc = '';
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE lc LIKE 'fo%');
SELECT sum(payload) FROM test_default_count_types WHERE lc LIKE 'fo%';

SELECT 'FixedString(4)';
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE empty(fs));
SELECT sum(payload) FROM test_default_count_types WHERE empty(fs);
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE notEmpty(fs));
SELECT sum(payload) FROM test_default_count_types WHERE notEmpty(fs);
SELECT sum(payload) FROM test_default_count_types WHERE fs = '\0\0\0\0\0';

SELECT 'Array and Map';
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE empty(arr) SETTINGS optimize_functions_to_subcolumns = 1);
SELECT sum(payload) FROM test_default_count_types WHERE empty(arr) SETTINGS optimize_functions_to_subcolumns = 1;
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE notEmpty(arr) SETTINGS optimize_functions_to_subcolumns = 0);
SELECT sum(payload) FROM test_default_count_types WHERE notEmpty(arr) SETTINGS optimize_functions_to_subcolumns = 0;
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE arr = [1, 2]);
SELECT sum(payload) FROM test_default_count_types WHERE arr = [1, 2];

SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE empty(m) SETTINGS optimize_functions_to_subcolumns = 1);
SELECT sum(payload) FROM test_default_count_types WHERE empty(m) SETTINGS optimize_functions_to_subcolumns = 1;
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE notEmpty(m) SETTINGS optimize_functions_to_subcolumns = 0);
SELECT sum(payload) FROM test_default_count_types WHERE notEmpty(m) SETTINGS optimize_functions_to_subcolumns = 0;
SELECT countIf(explain LIKE '%Statistics%') > 0, countIf(explain LIKE '%Parts: 2/3%') > 0
FROM (EXPLAIN indexes = 1 SELECT sum(payload) FROM test_default_count_types WHERE m = map('k', 1));
SELECT sum(payload) FROM test_default_count_types WHERE m = map('k', 1);

DROP TABLE test_default_count_types;

-- Soundness boundaries: `Nullable(String)` and DDL `DEFAULT`.
DROP TABLE IF EXISTS test_default_count_boundaries;
CREATE TABLE test_default_count_boundaries
(
    bucket UInt8,
    payload UInt64,
    ns Nullable(String) STATISTICS(basic),
    s_def String DEFAULT 'abc' STATISTICS(basic)
)
ENGINE = MergeTree
PARTITION BY bucket
ORDER BY tuple()
SETTINGS auto_statistics_types = '', nullable_serialization_version = 'basic';

INSERT INTO test_default_count_boundaries (bucket, payload, ns) VALUES (0, 1, NULL), (0, 2, NULL);
INSERT INTO test_default_count_boundaries VALUES (1, 10, '', ''), (1, 20, '', '');
INSERT INTO test_default_count_boundaries VALUES (2, 100, 'ok', 'x'), (2, 200, NULL, '');

SELECT 'Nullable(String) and DDL DEFAULT';
SELECT sum(payload) FROM test_default_count_boundaries WHERE ns = '';
SELECT sum(payload) FROM test_default_count_boundaries WHERE empty(ns);
SELECT sum(payload) FROM test_default_count_boundaries WHERE s_def = 'abc';
SELECT sum(payload) FROM test_default_count_boundaries WHERE s_def = '';
DROP TABLE test_default_count_boundaries;

-- Real columns and `Tuple`/`JSON` subcolumns named `*.size` or `*.size0` must not be confused with virtual size subcolumns.
DROP TABLE IF EXISTS test_default_count_shadowing;
CREATE TABLE test_default_count_shadowing
(
    bucket UInt8,
    payload UInt64,
    s String STATISTICS(basic),
    arr Array(Int32) STATISTICS(basic),
    `s.size` UInt64 STATISTICS(basic),
    `arr.size0` UInt64 STATISTICS(basic),
    a Tuple(x Tuple(size UInt64)),
    `a.x` String STATISTICS(basic),
    j JSON,
    `j.x` String STATISTICS(basic)
)
ENGINE = MergeTree
PARTITION BY bucket
ORDER BY tuple();

INSERT INTO test_default_count_shadowing VALUES
    (0, 1, 'nonempty', [1], 0, 0, tuple(tuple(0)), 'nonempty', '{"x":{"size":0}}', 'nonempty'),
    (0, 2, 'nonempty', [2], 0, 0, tuple(tuple(0)), 'nonempty', '{"x":{"size":0}}', 'nonempty');
INSERT INTO test_default_count_shadowing VALUES
    (1, 10, '', [], 5, 3, tuple(tuple(5)), '', '{"x":{"size":5}}', '');

SELECT 'Subcolumn shadowing';
SELECT sum(payload) FROM test_default_count_shadowing WHERE `s.size` = 0;
SELECT sum(payload) FROM test_default_count_shadowing WHERE `arr.size0` > 0;
SELECT sum(payload) FROM test_default_count_shadowing WHERE a.x.size = 0;
SELECT sum(payload) FROM test_default_count_shadowing WHERE j.x.size = 0;
DROP TABLE test_default_count_shadowing;

-- Unmaterialized `basic` statistics on a column must not appear under `Statistics -> Keys` when a sibling prunes.
DROP TABLE IF EXISTS test_default_count_unmaterialized_keys;
CREATE TABLE test_default_count_unmaterialized_keys
(
    bucket UInt8,
    id Int64 STATISTICS(basic),
    s String
)
ENGINE = MergeTree
PARTITION BY bucket
ORDER BY tuple()
SETTINGS auto_statistics_types = '';

INSERT INTO test_default_count_unmaterialized_keys VALUES (0, 10, ''), (0, 20, '');
INSERT INTO test_default_count_unmaterialized_keys VALUES (1, 100, 'a'), (1, 200, 'b');
ALTER TABLE test_default_count_unmaterialized_keys ADD STATISTICS s TYPE basic;

SELECT 'Unmaterialized statistics key';
SELECT
    countIf(explain LIKE '%Statistics%') > 0,
    countIf(trim(replaceAll(explain, '│', '')) = 'id') > 0,
    countIf(trim(replaceAll(explain, '│', '')) = 's') = 0
FROM (EXPLAIN indexes = 1 SELECT count() FROM test_default_count_unmaterialized_keys WHERE id > 50 AND s = '');
DROP TABLE test_default_count_unmaterialized_keys;
