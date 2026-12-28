CREATE EXTENSION pg_stat_monitor;

CREATE DATABASE db1;
CREATE DATABASE db2;

\c db1
CREATE TABLE t1 (a int);
CREATE TABLE t2 (b int);

CREATE FUNCTION add(int, int) RETURNS int
    AS 'SELECT $1 + $2;'
    LANGUAGE sql
    IMMUTABLE
    RETURNS NULL ON NULL INPUT;

\c db2
CREATE TABLE t1 (a int);
CREATE TABLE t3 (c int);

CREATE FUNCTION add(int, int) RETURNS int
    AS 'SELECT $1 + $2;'
    LANGUAGE sql
    IMMUTABLE
    RETURNS NULL ON NULL INPUT;

\c contrib_regression
SELECT pg_stat_monitor_reset();
\c db1
SELECT * FROM t1;
SELECT *, add(1, 2) FROM t1;
SELECT * /* x */ FROM t2;
SELECT * FROM t2;
-- Check that spaces and comments do not generate a different pgsm_query_id
SELECT     *     FROM t2 --WHATEVER;
;
SELECT     *     FROM t2 /* ...
...
More comments to check for spaces.
*/
     ;

\c db2
SELECT * FROM t1;
SELECT *, add(1, 2) FROM t1;

set pg_stat_monitor.pgsm_enable_pgsm_query_id = off;
SELECT * FROM t3;
set pg_stat_monitor.pgsm_enable_pgsm_query_id = on;
SELECT * FROM t3 WHERE c = 20;

\c contrib_regression
SELECT datname, pgsm_query_id, query, calls FROM pg_stat_monitor ORDER BY pgsm_query_id, query, datname;
SELECT pg_stat_monitor_reset();

\c db1
DROP TABLE t1;
DROP TABLE t2;
DROP FUNCTION add;

\c db2
DROP TABLE t1;
DROP TABLE t3;
DROP FUNCTION add;

\c contrib_regression

-- All executions of a statement in a transaction report the same query text
-- and pgsm_query_id

CREATE TABLE same_txn_test (a int);
SELECT pg_stat_monitor_reset();
BEGIN;
PREPARE same_txn_stmt AS SELECT count(*) FROM same_txn_test WHERE a = 1;
EXECUTE same_txn_stmt;
SELECT pgsm_query_id AS first_pgsm_query_id FROM pg_stat_monitor
    WHERE query LIKE 'PREPARE same_txn_stmt%' LIMIT 1 \gset
SELECT pg_stat_monitor_reset();
EXECUTE same_txn_stmt;
COMMIT;
SELECT DISTINCT query, pgsm_query_id = :first_pgsm_query_id AS same_pgsm_query_id
    FROM pg_stat_monitor WHERE query LIKE 'PREPARE same_txn_stmt%';
DEALLOCATE same_txn_stmt;
DROP TABLE same_txn_test;

DROP DATABASE db1;
DROP DATABASE db2;
DROP EXTENSION pg_stat_monitor;
