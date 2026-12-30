-- Tags: shard
-- https://github.com/ClickHouse/ClickHouse/issues/137737
-- A scalar subquery or `EXISTS` that reads the working table of a recursive CTE is evaluated in each step of the recursion.
-- It used to be evaluated once, during the analysis, when the table is empty.

SET enable_analyzer = 1;
-- A wrong constant can make the recursion infinite.
SET max_recursive_cte_evaluation_depth = 20;

SELECT 'filter';
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT k + 1 FROM t WHERE k < 3 AND (SELECT count() FROM t) > 0)
SELECT * FROM t ORDER BY k;

SELECT 'the value is different in each step';
WITH RECURSIVE t AS
(
    SELECT 1 AS step, toUInt64(0) AS previous_rows FROM numbers(2)
    UNION ALL
    SELECT step + 1, assumeNotNull((SELECT count() FROM t)) FROM t, numbers(2) WHERE step < 4
)
SELECT step, any(previous_rows), count() FROM t GROUP BY step ORDER BY step;

SELECT 'EXISTS';
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT k + 1 FROM t WHERE k < 6 AND EXISTS (SELECT 1 FROM t WHERE k < 3))
SELECT * FROM t ORDER BY k SETTINGS execute_exists_as_scalar_subquery = 1;
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT k + 1 FROM t WHERE k < 6 AND NOT EXISTS (SELECT 1 FROM t WHERE k >= 3))
SELECT * FROM t ORDER BY k SETTINGS execute_exists_as_scalar_subquery = 0;

SELECT 'empty result';
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT k + 1 FROM t WHERE k < 5 AND (SELECT k FROM t WHERE k > 2) IS NULL)
SELECT * FROM t ORDER BY k;

SELECT 'more than one row';
WITH RECURSIVE t AS (SELECT number AS k FROM numbers(2) UNION ALL SELECT k + 1 FROM t WHERE (SELECT k FROM t) < 3)
SELECT * FROM t FORMAT Null; -- { serverError INCORRECT_RESULT_OF_SCALAR_SUBQUERY }

SELECT 'types';
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k, toUInt64(1) AS s, [toUInt64(0)] AS a, toLowCardinality('a') AS l
    UNION ALL
    SELECT
        k + 1,
        assumeNotNull((SELECT max(k) AS m, sum(s) AS q FROM t).q) + k,
        (SELECT groupArray(k) FROM t),
        assumeNotNull((SELECT concat(max(l), 'b') FROM t))
    FROM t WHERE k < 4
)
SELECT * FROM t ORDER BY k;
WITH RECURSIVE t AS (SELECT 1 AS k UNION ALL SELECT (SELECT sum(k) + 100 FROM t) FROM t WHERE k < 300)
SELECT k, toTypeName(k) FROM t ORDER BY k;

SELECT 'subquery inside of a subquery';
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k
    UNION ALL
    SELECT k + 1 FROM t WHERE k < 4 AND (SELECT count() FROM t WHERE k = (SELECT max(k) FROM t)) = 1
)
SELECT * FROM t ORDER BY k;
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k
    UNION ALL
    SELECT k + 1 FROM t WHERE k IN (SELECT number FROM numbers(4) WHERE number >= (SELECT max(k) FROM t))
)
SELECT * FROM t ORDER BY k;

SELECT 'GROUP BY, HAVING, JOIN ON, ORDER BY, LIMIT BY, window';
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL (WITH (SELECT max(k) FROM t) AS m SELECT assumeNotNull(m) + 1 FROM t WHERE k < 4 GROUP BY m))
SELECT * FROM t ORDER BY k;
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT max(k) + 1 FROM t HAVING (SELECT max(k) FROM t) < 4)
SELECT * FROM t ORDER BY k;
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k
    UNION ALL
    SELECT n.number + 1 FROM t JOIN numbers(10) AS n ON n.number = t.k AND n.number <= (SELECT count() + 2 FROM t)
)
SELECT * FROM t ORDER BY k;
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k
    UNION ALL
    SELECT k + sum((SELECT max(k) FROM t)) OVER (ORDER BY k) FROM t WHERE k < 9 ORDER BY (SELECT max(k) FROM t), k LIMIT 1 BY (SELECT max(k) FROM t)
)
SELECT * FROM t ORDER BY k;

SELECT 'only the subquery reads the working table';
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT number FROM numbers(5) WHERE number = (SELECT max(k) + 1 FROM t))
SELECT * FROM t ORDER BY k;

SELECT 'two recursive members';
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k
    UNION ALL
    SELECT k + 1 FROM t WHERE k < 3 AND (SELECT count() FROM t) > 0
    UNION ALL
    SELECT k + 10 FROM t WHERE (SELECT max(k) FROM t) < 3
)
SELECT * FROM t ORDER BY k;

SELECT 'nested recursive CTE';
-- The subqueries of `inner_cte` read its own working table, that of `outer_cte`, and both.
WITH RECURSIVE outer_cte AS
(
    SELECT toUInt64(1) AS k, toUInt64(0) AS n
    UNION ALL
    SELECT outer_cte.k + 1, x.n
    FROM outer_cte,
    (
        WITH RECURSIVE inner_cte AS
        (
            SELECT toUInt64(1) AS n
            UNION ALL
            SELECT n + 1 FROM inner_cte
            WHERE (SELECT max(n) FROM inner_cte) + 1 <= (SELECT max(k) FROM outer_cte)
                AND (SELECT max(k) - max(n) FROM outer_cte, inner_cte) > 0
        )
        SELECT max(n) AS n FROM inner_cte
    ) AS x
    WHERE outer_cte.k < 5
)
SELECT * FROM outer_cte ORDER BY k;

SELECT 'the same value in the whole step';
WITH RECURSIVE t AS
(
    SELECT toUInt64(1) AS k, toUInt8(1) AS is_same
    UNION ALL
    SELECT k + 1, (SELECT max(generateUUIDv4(k)) FROM t) = (SELECT max(generateUUIDv4(k)) FROM t) FROM t WHERE k < 3
)
SELECT * FROM t ORDER BY k;

SELECT 'arguments that must be constant during the analysis';
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT k + 1 FROM t WHERE k < 3 LIMIT (SELECT count() FROM t))
SELECT * FROM t; -- { serverError INVALID_LIMIT_EXPRESSION }
WITH RECURSIVE t AS (SELECT toUInt64(1) AS k UNION ALL SELECT number + 2 FROM numbers(assumeNotNull((SELECT count() FROM t))))
SELECT * FROM t; -- { serverError UNSUPPORTED_METHOD }

DROP TABLE IF EXISTS edges;
DROP TABLE IF EXISTS src;
DROP TABLE IF EXISTS dst;
DROP TABLE IF EXISTS mv;

CREATE TABLE edges (a UInt64, b UInt64) ENGINE = MergeTree ORDER BY a;
INSERT INTO edges SELECT number, number + 1 FROM numbers(10000);

SELECT 'index and query condition cache';
WITH RECURSIVE t AS (SELECT toUInt64(5) AS k UNION ALL SELECT b FROM edges WHERE a = (SELECT max(k) FROM t) AND a < 8)
SELECT * FROM t ORDER BY k SETTINGS use_query_condition_cache = 1;
WITH RECURSIVE t AS (SELECT toUInt64(5) AS k UNION ALL SELECT b FROM edges WHERE b = (SELECT max(k) + 1 FROM t) AND b < 9)
SELECT * FROM t ORDER BY k SETTINGS use_query_condition_cache = 1;

SELECT 'distributed';
WITH RECURSIVE t AS
(
    SELECT toUInt64(5) AS k
    UNION ALL
    SELECT DISTINCT b FROM remote('127.0.0.{1,2}', currentDatabase(), edges) WHERE a = (SELECT max(k) FROM t) AND a < 8
)
SELECT * FROM t ORDER BY k;

SELECT 'materialized view';
CREATE TABLE src (x UInt64) ENGINE = MergeTree ORDER BY x;
CREATE TABLE dst (k UInt64) ENGINE = MergeTree ORDER BY k;
CREATE MATERIALIZED VIEW mv TO dst AS
WITH RECURSIVE t AS (SELECT x AS k FROM src UNION ALL SELECT k + 1 FROM t WHERE k < 3 AND (SELECT count() FROM t) > 0)
SELECT k FROM t;
INSERT INTO src VALUES (1);
INSERT INTO src VALUES (2);
SELECT * FROM dst ORDER BY k;

DROP TABLE mv;
DROP TABLE dst;
DROP TABLE src;
DROP TABLE edges;
