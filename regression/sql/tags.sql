CREATE EXTENSION pg_stat_monitor;
Set pg_stat_monitor.pgsm_extract_comments = on;
SELECT pg_stat_monitor_reset();
SELECT 1 AS num /* { "application", psql_app, "real_ip", 192.168.1.3) */;
SELECT query, comments FROM pg_stat_monitor ORDER BY query COLLATE "C";

-- comments are extracted from the whole text of a query that is longer than
-- pgsm_query_max_len
SELECT pg_stat_monitor_reset();
SELECT setting::int AS max_len FROM pg_settings WHERE name = 'pg_stat_monitor.pgsm_query_max_len' \gset
SELECT format('SELECT length(%L) AS len /* late comment */', repeat('x', :max_len)) AS long_query \gset
:long_query;
SELECT length(query) = :max_len AS query_truncated, comments
FROM pg_stat_monitor WHERE query LIKE 'SELECT length(''x%';

-- and only the part of the text that can be stored is kept till the end of
-- the transaction
BEGIN;
SELECT format('SELECT length(%L) AS len', repeat('x', 1000000)) AS huge_query \gset
:huge_query;
SELECT total_bytes < 100000 AS local_store_bounded
FROM pg_backend_memory_contexts WHERE name = 'pg_stat_monitor local store';
COMMIT;

SELECT pg_stat_monitor_reset();
DROP EXTENSION pg_stat_monitor;
