-- `EXISTS` is folded into a constant when a query runs, but not when a view is created. The branch of `if` or `multiIf`
-- that it chooses must not affect the name of the column: a materialized view matches columns by name and
-- fills a column that it does not find with the default value.

SET enable_analyzer = 1;
SET execute_exists_as_scalar_subquery = 1;

DROP TABLE IF EXISTS mv_case;
DROP TABLE IF EXISTS mv_case_second;
DROP TABLE IF EXISTS mv_case_else;
DROP TABLE IF EXISTS mv_in;
DROP TABLE IF EXISTS mv_scalar;
DROP TABLE IF EXISTS mv_false;
DROP TABLE IF EXISTS mv_nested;
DROP TABLE IF EXISTS mv_expression;
DROP TABLE IF EXISTS mv_constant;
DROP TABLE IF EXISTS mv_always_constant;
DROP TABLE IF EXISTS src;

CREATE TABLE src (a Int32) ENGINE = Memory;

CREATE MATERIALIZED VIEW mv_case ENGINE = Memory AS
    SELECT CASE WHEN EXISTS (SELECT 1) THEN 7 WHEN EXISTS (SELECT 1) THEN 8 ELSE 9 END FROM src;
CREATE MATERIALIZED VIEW mv_case_second ENGINE = Memory AS
    SELECT CASE WHEN EXISTS (SELECT 1 WHERE 0) THEN (SELECT 7) WHEN EXISTS (SELECT 1) THEN (SELECT 8) ELSE (SELECT 9) END FROM src;
CREATE MATERIALIZED VIEW mv_case_else ENGINE = Memory AS
    SELECT CASE WHEN EXISTS (SELECT 1 WHERE 0) THEN (SELECT 7) WHEN a = 5 THEN (SELECT 8) ELSE (SELECT 9) END FROM src;
CREATE MATERIALIZED VIEW mv_in ENGINE = Memory AS SELECT if(EXISTS (SELECT 1), 1, a IN (SELECT 1)) FROM src;
CREATE MATERIALIZED VIEW mv_scalar ENGINE = Memory AS SELECT if(EXISTS (SELECT 1), 6, (SELECT 5)) FROM src;
CREATE MATERIALIZED VIEW mv_false ENGINE = Memory AS SELECT if(EXISTS (SELECT 1 WHERE 0), (SELECT 5), (SELECT 6)) FROM src;
CREATE MATERIALIZED VIEW mv_nested ENGINE = Memory AS
    SELECT if(EXISTS (SELECT 1), if(NOT EXISTS (SELECT 1), (SELECT 2), (SELECT 3)), if(EXISTS (SELECT 1), 4, (SELECT 5))) FROM src;
CREATE MATERIALIZED VIEW mv_expression ENGINE = Memory AS
    SELECT if(NOT EXISTS (SELECT 1 WHERE 0) AND 1, 6, (SELECT 5)), (SELECT 4) FROM src;

-- These conditions are constant when a view is created too, and the unreachable branch is analyzed first there.
CREATE MATERIALIZED VIEW mv_constant ENGINE = Memory AS SELECT if(1, 6, (SELECT 5)), multiIf(0, (SELECT 1), 1, 2, (SELECT 3)) FROM src;
CREATE MATERIALIZED VIEW mv_always_constant ENGINE = Memory AS SELECT if(EXISTS (SELECT 1) AND 0, (SELECT 5), 6) FROM src;

INSERT INTO src VALUES (1);

SELECT 'mv_case', * FROM mv_case;
SELECT 'mv_case_second', * FROM mv_case_second;
SELECT 'mv_case_else', * FROM mv_case_else;
SELECT 'mv_in', * FROM mv_in;
SELECT 'mv_scalar', * FROM mv_scalar;
SELECT 'mv_false', * FROM mv_false;
SELECT 'mv_nested', * FROM mv_nested;
SELECT 'mv_expression', * FROM mv_expression;
SELECT 'mv_constant', * FROM mv_constant;
SELECT 'mv_always_constant', * FROM mv_always_constant;

-- The unreachable branch can still be invalid.
SELECT if(EXISTS (SELECT 1), 1, unknown_column), if(EXISTS (SELECT 1 WHERE 0), unknown_column, 2);
SELECT multiIf(EXISTS (SELECT 1 WHERE 0), unknown_column, EXISTS (SELECT 1), 3, unknown_column, 4, unknown_column);
SELECT multiIf(EXISTS (SELECT 1 WHERE 0), unknown_column, a = 1, 3, 4) FROM src; -- { serverError UNKNOWN_IDENTIFIER }

DROP TABLE mv_case;
DROP TABLE mv_case_second;
DROP TABLE mv_case_else;
DROP TABLE mv_in;
DROP TABLE mv_scalar;
DROP TABLE mv_false;
DROP TABLE mv_nested;
DROP TABLE mv_expression;
DROP TABLE mv_constant;
DROP TABLE mv_always_constant;
DROP TABLE src;
