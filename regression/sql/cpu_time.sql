--
-- CPU time
--

CREATE EXTENSION pg_stat_monitor;
SET pg_stat_monitor.pgsm_track = 'all';

-- The heavy outer execution calls the cheap inner one while still running,
-- and both have the same query ID.
CREATE FUNCTION cpu_rec(n int) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    PERFORM count(*), CASE WHEN n > 3 THEN cpu_rec(3) END FROM generate_series(1, n);
END
$$;

SELECT pg_stat_monitor_reset() IS NOT NULL AS t;
SELECT cpu_rec(300000);

-- A statement's CPU time includes its nested statements.
SELECT top_cpu >= outer_cpu AS top_includes_outer,
       top_cpu < outer_cpu * 1.25 AS top_not_inflated
FROM (SELECT sum(cpu_user_time + cpu_sys_time) FILTER (WHERE query LIKE 'SELECT cpu_rec%') AS top_cpu,
             sum(cpu_user_time + cpu_sys_time) FILTER (WHERE top_query LIKE 'SELECT cpu_rec%') AS outer_cpu
      FROM pg_stat_monitor) s;

-- Every execution has its own CPU time, even when query ID is the same.
SELECT queryids = 1 AS same_query,
       inner_cpu * 10 < outer_cpu AS outer_keeps_own_cpu
FROM (SELECT count(DISTINCT queryid) AS queryids,
             sum(cpu_user_time + cpu_sys_time) FILTER (WHERE top_query LIKE 'SELECT cpu_rec%') AS outer_cpu,
             sum(cpu_user_time + cpu_sys_time) FILTER (WHERE top_query LIKE '%generate_series%') AS inner_cpu
      FROM pg_stat_monitor WHERE query LIKE '%generate_series%') s;

-- A cursor's CPU time is the sum of its fetches, excluding the work done
-- while it is suspended.
SELECT pg_stat_monitor_reset() IS NOT NULL AS t;
BEGIN;
-- Open cursor "c" from PL/pgSQL, as before PG18 DECLARE CURSOR's query has no
-- query ID.  The cursor stays open until the end of the transaction.
DO $$
DECLARE
    c refcursor := 'c';
BEGIN
    OPEN c FOR SELECT (SELECT count(*) FROM generate_series(1, 500000 + i)) FROM generate_series(1, 2) i;
END
$$;
FETCH 1 FROM c;
SELECT count(*) FROM generate_series(1, 2000000); -- other work while cursor is suspended
FETCH 1 FROM c;
CLOSE c;
COMMIT;

SELECT cursor_cpu * 1.25 > fetch_cpu AS cursor_keeps_all_fetches,
       cursor_cpu <= fetch_cpu AS cursor_not_inflated
FROM (SELECT sum(cpu_user_time + cpu_sys_time) FILTER (WHERE query LIKE 'SELECT (SELECT count(*)%') AS cursor_cpu,
             sum(cpu_user_time + cpu_sys_time) FILTER (WHERE query LIKE 'FETCH%' OR query LIKE 'CLOSE%') AS fetch_cpu
      FROM pg_stat_monitor) s;

-- Nested utility statements do not overwrite the CPU time of the parent utility statement.
SELECT pg_stat_monitor_reset() IS NOT NULL AS t;
DO $outer$
BEGIN
    PERFORM count(*) FROM generate_series(1, 2000000);
    EXECUTE 'DO $nested$ BEGIN END $nested$';
END
$outer$;

SELECT outer_cpu >= child_cpu AS outer_includes_child
FROM (SELECT sum(cpu_user_time + cpu_sys_time) FILTER (WHERE query LIKE 'DO $outer$%') AS outer_cpu,
             sum(cpu_user_time + cpu_sys_time) FILTER (WHERE query LIKE 'SELECT count(*)%') AS child_cpu
      FROM pg_stat_monitor) s;

DROP FUNCTION cpu_rec(int);
DROP EXTENSION pg_stat_monitor;
