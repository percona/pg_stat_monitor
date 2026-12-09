CREATE EXTENSION pg_stat_monitor;
SET pg_stat_monitor.pgsm_track = 'all';
SELECT pg_stat_monitor_reset();
CREATE FUNCTION add(int, int) RETURNS int AS
$$
BEGIN
    RETURN (SELECT $1 + $2);
END
$$ LANGUAGE plpgsql;

CREATE FUNCTION add2(int, int) RETURNS int AS
$$
BEGIN
    RETURN add($1, $2);
END
$$ LANGUAGE plpgsql;

SELECT add2(1, 2);
SELECT query, top_query FROM pg_stat_monitor ORDER BY query COLLATE "C";

-- top_query is truncated to pgsm_query_max_len
SELECT pg_stat_monitor_reset();
SELECT setting::int AS max_len FROM pg_settings WHERE name = 'pg_stat_monitor.pgsm_query_max_len' \gset
SELECT format('SELECT add(1, 2) /* %s */', repeat('x', :max_len)) AS long_query \gset
:long_query;
SELECT query, top_query = left(:'long_query', :max_len) AS top_query_truncated
FROM pg_stat_monitor WHERE top_query IS NOT NULL ORDER BY query COLLATE "C";

-- a statement can free its own text while it is running
CREATE FUNCTION top_query_dealloc() RETURNS int AS
$$
BEGIN
    DEALLOCATE top_query_stmt;
    RETURN add(1, 2);
END
$$ LANGUAGE plpgsql;

PREPARE top_query_stmt AS SELECT top_query_dealloc();
SELECT pg_stat_monitor_reset();
DO $$ BEGIN EXECUTE 'EXPLAIN ANALYZE EXECUTE top_query_stmt'; END $$;
SELECT query, top_query FROM pg_stat_monitor WHERE top_query LIKE '%top_query_dealloc%';
DROP FUNCTION top_query_dealloc;

-- make sure that we handle nested queries correctly

DO $$
DECLARE
    i int;
BEGIN
    -- default stack limit is 2000kB, 50000 is much larger than that
    FOR i IN 1..50000 LOOP
        EXECUTE format('SELECT %s', i);
    END LOOP;
END
$$;

SELECT pg_stat_monitor_reset();
DROP EXTENSION pg_stat_monitor;
