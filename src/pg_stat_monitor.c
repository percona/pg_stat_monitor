/*-------------------------------------------------------------------------
 *
 * pg_stat_monitor.c
 *	  Track statement execution times across a whole database cluster.
 *
 * Portions Copyright © 2018-2025, Percona LLC and/or its affiliates
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 *
 * Portions Copyright (c) 1994, The Regents of the University of California
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>

#include <arpa/inet.h>
#include <math.h>
#include <sys/resource.h>
#include <sys/time.h>

#include <access/hash.h>
#include <access/parallel.h>
#include <access/xact.h>
#include <catalog/pg_authid.h>
#include <catalog/pg_class.h>
#include <commands/dbcommands.h>
#include <commands/explain.h>
#include <executor/instrument.h>
#include <funcapi.h>
#include <jit/jit.h>
#include <libpq/libpq-be.h>
#include <mb/pg_wchar.h>
#include <miscadmin.h>
#include <nodes/pg_list.h>
#include <optimizer/planner.h>
#include <parser/analyze.h>
#include <parser/scansup.h>
#include <storage/ipc.h>
#include <storage/proc.h>
#include <storage/shmem.h>
#include <tcop/utility.h>
#include <utils/acl.h>
#include <utils/builtins.h>
#include <utils/hsearch.h>
#include <utils/lsyscache.h>
#include <utils/memutils.h>
#include <utils/tuplestore.h>

#if PG_VERSION_NUM >= 180000
#include <commands/explain_state.h>
#include <commands/explain_format.h>
#endif

#if PG_VERSION_NUM < 190000
#include <parser/scanner.h>
#endif

#include "guc.h"
#include "hash_query.h"

#define BUILD_VERSION "2.4.1"

#if PG_VERSION_NUM >= 180000
PG_MODULE_MAGIC_EXT(.name = "pg_stat_monitor",.version = BUILD_VERSION);
#else
PG_MODULE_MAGIC;
#endif

/* Number of output arguments (columns) for various API versions */
#define PG_STAT_MONITOR_COLS_V1_0	52
#define PG_STAT_MONITOR_COLS_V2_0	64
#define PG_STAT_MONITOR_COLS_V2_1	70
#define PG_STAT_MONITOR_COLS_V2_3	73
#define PG_STAT_MONITOR_COLS_V2_4	75
#define PG_STAT_MONITOR_COLS		PG_STAT_MONITOR_COLS_V2_4	/* maximum of above */

#define pgsm_enabled(level) \
    (!IsParallelWorker() && \
    (pgsm_track == PGSM_TRACK_ALL || \
    (pgsm_track == PGSM_TRACK_TOP && (level) == 0)))

#define PGSM_INVALID_IP 0xFFFFFFFF

 /*
  * Extension version number, for supporting older extension versions' objects
  */
typedef enum pgsmVersion
{
	PGSM_V1_0 = 0,
	PGSM_V2_0,
	PGSM_V2_1,
	PGSM_V2_3,
	PGSM_V2_4,
} pgsmVersion;

/*---- Initialization Function Declarations ----*/
void		_PG_init(void);

static MemoryContext PgsmMemoryContext;

/* Current nesting depth of planner/ExecutorRun/ProcessUtility calls */
static int	nesting_level = 0;

#if PG_VERSION_NUM < 170000
/* Before planner nesting level was counted separately */
static int	plan_nested_level = 0;
#endif

#if PG_VERSION_NUM >= 190000
#define pgsm_query_instr(qd)	((qd)->query_instr)
#else
#define pgsm_query_instr(qd)	((qd)->totaltime)
#endif

/* Histogram bucket variables */
static double hist_bucket_min;
static double hist_bucket_max;
static int	hist_bucket_count_user;
static int	hist_bucket_count_total;

/* Upper bounds of histogram buckets, last one INFINITY */
static double hist_bucket_timings[MAX_RESPONSE_BUCKET + 2];

/*
 * Represents a running statement in the execution stack.
 */
typedef struct pgsmRunningStmt
{
	int64		queryid;
	char	   *query_text;
	int			nesting_level;	/* nesting level the statement runs at */
	struct pgsmRunningStmt *prev;	/* parent statement */
} pgsmRunningStmt;

static pgsmRunningStmt *running_stmt = NULL;

static HTAB *query_exec_hash = NULL;
static List *parsed_stmts = NIL;
static List *planned_stmts = NIL;

static char relations[REL_LST][REL_LEN];

static int	num_relations;		/* Number of relation in the query */
static bool system_init = false;

/* Cached per-backend information */
static char datname[NAMEDATALEN];
static uint32 client_ip = PGSM_INVALID_IP;

/* Query buffer, store queries' text. */
static char *pgsm_explain(QueryDesc *queryDesc);

static void pgsm_shmem_startup(void);
static void extract_query_comments(const char *query, int query_len, char *comments, size_t max_len);
static void set_histogram_bucket_timings(void);
static double histogram_bucket_boundary(int index);
static int	get_histogram_bucket(double q_time);

static bool IsSystemInitialized(void);
static double time_diff(struct timeval end, struct timeval start);
static void request_additional_shared_resources(void);

/* Hooks */
#if PG_VERSION_NUM >= 150000
static shmem_request_hook_type prev_shmem_request_hook = NULL;
#endif
static planner_hook_type planner_hook_next = NULL;
static post_parse_analyze_hook_type prev_post_parse_analyze_hook = NULL;
static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;
static emit_log_hook_type prev_emit_log_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;
static ExecutorCheckPerms_hook_type prev_ExecutorCheckPerms_hook = NULL;

#if PG_VERSION_NUM >= 150000
static void pgsm_shmem_request(void);
#endif
static void pgsm_emit_log_hook(ErrorData *edata);
#if PG_VERSION_NUM >= 190000
static void pgsm_post_parse_analyze(ParseState *pstate, Query *query, const JumbleState *jstate);
#else
static void pgsm_post_parse_analyze(ParseState *pstate, Query *query, JumbleState *jstate);
#endif
static void pgsm_ExecutorStart(QueryDesc *queryDesc, int eflags);
#if PG_VERSION_NUM >= 180000
static void pgsm_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count);
#else
static void pgsm_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count, bool execute_once);
#endif
static void pgsm_ExecutorFinish(QueryDesc *queryDesc);
static void pgsm_ExecutorEnd(QueryDesc *queryDesc);
#if PG_VERSION_NUM >= 160000
static bool pgsm_ExecutorCheckPerms(List *rangeTable, List *rtePermInfos, bool ereport_on_violation);
#else
static bool pgsm_ExecutorCheckPerms(List *rangeTable, bool ereport_on_violation);
#endif
#if PG_VERSION_NUM >= 190000
static PlannedStmt *pgsm_planner_hook(Query *parse, const char *query_string,
									  int cursorOptions, ParamListInfo boundParams,
									  ExplainState *es);
#else
static PlannedStmt *pgsm_planner_hook(Query *parse, const char *query_string,
									  int cursorOptions, ParamListInfo boundParams);
#endif
static void pgsm_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
								bool readOnlyTree,
								ProcessUtilityContext context,
								ParamListInfo params, QueryEnvironment *queryEnv,
								DestReceiver *dest,
								QueryCompletion *qc);

PG_FUNCTION_INFO_V1(pg_stat_monitor_version);
PG_FUNCTION_INFO_V1(pg_stat_monitor_reset);
PG_FUNCTION_INFO_V1(pg_stat_monitor_1_0);
PG_FUNCTION_INFO_V1(pg_stat_monitor_2_0);
PG_FUNCTION_INFO_V1(pg_stat_monitor_2_1);
PG_FUNCTION_INFO_V1(pg_stat_monitor_2_3);
PG_FUNCTION_INFO_V1(pg_stat_monitor_2_4);
PG_FUNCTION_INFO_V1(pg_stat_monitor);
PG_FUNCTION_INFO_V1(get_histogram_timings);
PG_FUNCTION_INFO_V1(pg_stat_monitor_hook_stats);
PG_FUNCTION_INFO_V1(pg_stat_monitor_decode_error_level);
PG_FUNCTION_INFO_V1(pg_stat_monitor_get_cmd_type);

static uint32 pg_get_client_addr(void);
static void pgsm_set_cached_info(void);
static Datum intarray_get_datum(const int32 *arr, int len);

static int64 pgsm_hash_string(const char *str, int len);

/*
 * Statement statistics.
 */
typedef struct pgsmQueryStats
{
	pgsmHashKey key;			/* key used to find/create the shared
								 * pgsmEntry */
	int64		pgsm_query_id;	/* pgsm generate normalized query hash */
	char	   *query;			/* query text */
	char	   *comments;		/* comments of the query, NULL if none or not
								 * extracted */
	char		appname[NAMEDATALEN];	/* application name */
	char		username[NAMEDATALEN];	/* user name */
	CmdType		cmd_type;		/* query command type
								 * SELECT/UPDATE/DELETE/INSERT */

	int64		plancalls;		/* # of times the statement was planned */
	int			plan_origin;	/* plan origin of this execution */
	double		plan_total_time;	/* planning time, in msec */
	double		exec_total_time;	/* execution time, in msec */
	int64		rows;			/* # of retrieved or affected rows */
	Blocks		blocks;
	JitInfo		jitinfo;
	Wal_Usage	walusage;
	SysInfo		sysinfo;
	int			parallel_workers_to_launch;
	int			parallel_workers_launched;
} pgsmQueryStats;

/*
 * State of one execution of a statement. We cannot rely on queryId because
 * executions of the same statement can overlap (open cursors, recursion), so
 * use queryDesc to reference the exact execution.
 */
typedef struct pgsmQueryExec
{
	QueryDesc  *queryDesc;		/* hash key - MUST BE FIRST */
	pgsmQueryStats stats;		/* statistics of the execution */
} pgsmQueryExec;

static void pgsm_create_query_exec_hash(void);
static void pgsm_fill_query_stats(pgsmQueryStats *stats, int64 queryid, CmdType cmd_type);
static void pgsm_create_query_exec(QueryDesc *queryDesc);
static pgsmQueryExec *pgsm_find_query_exec(QueryDesc *queryDesc);
static void pgsm_query_exec_cleanup_callback(void *arg);
static void pgsm_add_cpu_time(SysInfo *sys_info, const struct rusage *rusage_start);

/* Maximum number of parsed statements to keep */
#define PGSM_PARSED_STMTS_MAX	256

/* Maximum number of planning counters to keep */
#define PGSM_PLANNED_STMTS_MAX	256

/*
 * Normalized text and pgsm_query_id of a statement, collected by parse
 * analysis: the locations of constants are not available later.
 *
 * Only statements with constants get a record.  Without constants, the
 * normalized text is the same as the source text, so executions use their
 * own source text and calculate pgsm_query_id from it.
 *
 * A statement is analyzed once, but can be executed any number of times, so
 * executions only read the record: it lives till the end of the transaction.
 * It follows the settings in force at analysis, even if they change before
 * the statement is executed.  A statement analyzed again in the same
 * transaction keeps its first record.
 *
 * The record is looked up by query id, the user the statement is analyzed
 * and run as, and the statement's source text.  Without the user, an
 * execution by one role could report the text of another role's statement
 * with the same query id, e.g. one run in a SECURITY DEFINER function.
 * Without the text, statements with the same query id but different text,
 * e.g. differing only in keyword case or column aliases, would report each
 * other's text.  Only statements produced by rewrite rules are looked up
 * without the text, see pgsm_set_query_text.
 */
typedef struct pgsmParsedStmt
{
	/* These fields uniquely identify the parsed statement */
	int64		queryid;
	Oid			userid;
	int64		query_hash;		/* hash of the statement's SOURCE text */

	int64		pgsm_query_id;
	char	   *norm_query;		/* normalized text clipped to
								 * pgsm_query_max_len, NULL if
								 * pgsm_normalized_query is off */
} pgsmParsedStmt;

static void pgsm_add_parsed_stmt(int64 queryid, Oid userid, const char *query_text, int query_len, const char *norm_query, int norm_len);
static pgsmParsedStmt *pgsm_find_parsed_stmt(int64 queryid, Oid userid, const char *query_text, int query_len);
static void pgsm_set_query_text(pgsmQueryStats *stats, MemoryContext cxt, const char *source_text, int location, int len);
static char *pgsm_trim_and_copy_query_text(MemoryContext cxt, const char *query_text, int query_len);
static char *pgsm_trim_and_copy_query_comments(MemoryContext cxt, const char *query_text, int query_len);

/*
 * Planning counters of a statement that was planned, but not started yet.
 *
 * They belong to one execution only: the next execution of the statement
 * claims them.  That includes counters of a planning that was never executed,
 * e.g. in an aborted subtransaction: the work was done, so it is counted, as
 * in pg_stat_statements.
 */
typedef struct pgsmPlannedStmt
{
	/* These fields uniquely identify the planned statement */
	int64		queryid;
	Oid			userid;

	int64		plancalls;		/* # of times the statement was planned */
	double		plan_total_time;	/* planning time, in msec */
	BufferUsage bufusage;		/* buffer usage of planning */
	WalUsage	walusage;		/* WAL usage of planning */
} pgsmPlannedStmt;

static pgsmPlannedStmt *pgsm_add_planned_stmt(int64 queryid, Oid userid);
static pgsmPlannedStmt *pgsm_find_planned_stmt(int64 queryid, Oid userid);
static void pgsm_delete_planned_stmt(pgsmPlannedStmt *planned);
static int64 get_pgsm_query_id_hash(const char *norm_query, int len);

static MemoryContext pgsm_memory_context(void);
static void pgsm_cleanup_callback(void *arg);
static void pgsm_store_error(const char *query, const ErrorData *edata);

/*---- Local variables ----*/
static MemoryContextCallback mem_cxt_reset_callback =
{
	.func = pgsm_cleanup_callback,
	.arg = NULL
};

static void pgsm_update_query_stats(pgsmQueryStats *stats,
									int64 plancalls,
									double plan_total_time,
									double exec_total_time,
									uint64 rows,
									const BufferUsage *bufusage,
									const WalUsage *walusage,
									const struct JitInstrumentation *jitusage,
									int parallel_workers_to_launch,
									int parallel_workers_launched,
									int plan_origin);
static void pgsm_merge_stats(Counters *dst, const pgsmQueryStats *src);
static void pgsm_store(const pgsmQueryStats *stats, const PlanInfo *plan_info,
					   const ErrorInfo *error);

static void pg_stat_monitor_internal(FunctionCallInfo fcinfo,
									 pgsmVersion api_version,
									 bool showtext);

static char *generate_normalized_query(const JumbleState *jstate, const char *query,
									   int query_loc, int *query_len_p);
#if PG_VERSION_NUM < 190000
static LocationLen *ComputeConstantLengths(const JumbleState *jstate,
										   const char *query, int query_loc);
static int	comp_location(const void *a, const void *b);
#endif

static uint64 get_next_wbucket(pgsmSharedState *pgsm);

/*
 * To prevent deadlocks against our own backend we need to disable error
 * capture while holding the LWLock. The error capture hook is responsible
 * itself for re-enabling data capture when called on ERROR or above since
 * then we may not have been able to call pgsm_lock_release() due to the
 * statement being aborted.
 */
static bool disable_error_capture = false;

static void pgsm_lock_aquire(pgsmSharedState *pgsm, LWLockMode mode);
static void pgsm_lock_release(pgsmSharedState *pgsm);

/*
 * Module load callback
 */
/*  cppcheck-suppress unusedFunction */
void
_PG_init(void)
{
	elog(DEBUG2, "[pg_stat_monitor] pg_stat_monitor: %s().", __FUNCTION__);

	/*
	 * In order to create our shared memory area, we have to be loaded via
	 * shared_preload_libraries.  If not, fall out without hooking into any of
	 * the main system.  (We don't throw error here because it seems useful to
	 * allow the pg_stat_monitor functions to be created even when the module
	 * isn't active.  The functions must protect themselves against being
	 * called then, however.)
	 */
	if (!process_shared_preload_libraries_in_progress)
		return;

	/* Initialize the GUC variables */
	init_guc();

	set_histogram_bucket_timings();

	/*
	 * Inform the postmaster that we want to enable query_id calculation if
	 * compute_query_id is set to auto.
	 */
	EnableQueryId();

	EmitWarningsOnPlaceholders("pg_stat_monitor");

	/*
	 * Install hooks.
	 */
#if PG_VERSION_NUM >= 150000
	prev_shmem_request_hook = shmem_request_hook;
	shmem_request_hook = pgsm_shmem_request;
#else
	request_additional_shared_resources();
#endif
	prev_shmem_startup_hook = shmem_startup_hook;
	shmem_startup_hook = pgsm_shmem_startup;
	prev_post_parse_analyze_hook = post_parse_analyze_hook;
	post_parse_analyze_hook = pgsm_post_parse_analyze;
	prev_ExecutorStart = ExecutorStart_hook;
	ExecutorStart_hook = pgsm_ExecutorStart;
	prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = pgsm_ExecutorRun;
	prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = pgsm_ExecutorFinish;
	prev_ExecutorEnd = ExecutorEnd_hook;
	ExecutorEnd_hook = pgsm_ExecutorEnd;
	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = pgsm_ProcessUtility;
	planner_hook_next = planner_hook;
	planner_hook = pgsm_planner_hook;
	prev_emit_log_hook = emit_log_hook;
	emit_log_hook = pgsm_emit_log_hook;
	prev_ExecutorCheckPerms_hook = ExecutorCheckPerms_hook;
	ExecutorCheckPerms_hook = pgsm_ExecutorCheckPerms;

	pgsm_create_query_exec_hash();
}

/*
 * Create the hash table for tracking executions.
 */
static void
pgsm_create_query_exec_hash(void)
{
	HASHCTL		ctl;

	ctl.keysize = sizeof(QueryDesc *);
	ctl.entrysize = sizeof(pgsmQueryExec);
	ctl.hcxt = TopMemoryContext;
	query_exec_hash = hash_create("pg_stat_monitor executions", 16, &ctl,
								  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

/*
 * shmem_startup hook: allocate or attach to shared memory,
 * then load any pre-existing statistics from file.
 * Also create and load the query-texts file, which is expected to exist
 * (even if empty) while the module is enabled.
 */
static void
pgsm_shmem_startup(void)
{
	if (prev_shmem_startup_hook)
		prev_shmem_startup_hook();

	pgsm_startup();

	system_init = true;
}

static void
request_additional_shared_resources(void)
{
	/*
	 * Request additional shared resources.  (These are no-ops if we're not in
	 * the postmaster process.)  We'll allocate or attach to the shared
	 * resources in pgsm_shmem_startup().
	 */
	RequestAddinShmemSpace(pgsm_ShmemSize());
	RequestNamedLWLockTranche("pg_stat_monitor", 1);
}

/*
 * Select the version of pg_stat_monitor.
 */
Datum
pg_stat_monitor_version(PG_FUNCTION_ARGS)
{
	PG_RETURN_TEXT_P(cstring_to_text(BUILD_VERSION));
}

#if PG_VERSION_NUM >= 150000
/*
 * shmem_request hook: request additional shared resources.  We'll allocate or
 * attach to the shared resources in pgsm_shmem_startup().
 */
static void
pgsm_shmem_request(void)
{
	if (prev_shmem_request_hook)
		prev_shmem_request_hook();
	request_additional_shared_resources();
}
#endif

/*
 * Post-parse-analysis hook: mark query with a queryId
 */
static void
#if PG_VERSION_NUM >= 190000
pgsm_post_parse_analyze(ParseState *pstate, Query *query, const JumbleState *jstate)
#else
pgsm_post_parse_analyze(ParseState *pstate, Query *query, JumbleState *jstate)
#endif
{
	const char *query_text;
	int			query_len;
	char	   *norm_query;
	int			norm_query_len;
	int			location;

	if (prev_post_parse_analyze_hook)
		prev_post_parse_analyze_hook(pstate, query, jstate);

	/* Safety check... */
	if (!IsSystemInitialized())
		return;

	if (!pgsm_enabled(nesting_level))
		return;

	/*
	 * Nothing to do if compute_query_id isn't enabled and no other module
	 * computed a query identifier.
	 */
	if (query->queryId == INT64CONST(0))
		return;

	/*
	 * If it's EXECUTE, clear the queryId so that stats will accumulate for
	 * the underlying PREPARE.  But don't do this if we're not tracking
	 * utility statements, to avoid messing up another extension that might be
	 * tracking them.
	 */
	if (query->utilityStmt)
	{
		/* See pgsm_ProcessUtility for more details regarding this skip logic */
		if (!pgsm_track_utility ||
			IsA(query->utilityStmt, PrepareStmt) ||
			IsA(query->utilityStmt, DeallocateStmt))
			return;

		if (IsA(query->utilityStmt, ExecuteStmt))
		{
			query->queryId = INT64CONST(0);
			return;
		}
	}

	/*
	 * Nothing to save if there are no constants to normalize, or if neither
	 * pgsm_query_id nor the normalized text is needed.  Executions use their
	 * own source text then.
	 */
	if (jstate == NULL || jstate->clocations_count == 0 ||
		!(pgsm_enable_pgsm_query_id || pgsm_normalized_query))
		return;

	/*
	 * Normalize the query now and save the result for its executions, as
	 * jstate is not available later.
	 */
	query_text = pstate->p_sourcetext;
	location = query->stmt_location;
	query_len = query->stmt_len;

	/* We should always have a valid query. */
	query_text = CleanQuerytext(query_text, &location, &query_len);

	/* Generate a normalized query */
	norm_query_len = query_len;
	norm_query = generate_normalized_query(jstate,
										   query_text,	/* query */
										   location,	/* query location */
										   &norm_query_len);

	if (pgsm_find_parsed_stmt(query->queryId, GetUserId(),
							  query_text, query_len) == NULL)
		pgsm_add_parsed_stmt(query->queryId, GetUserId(), query_text, query_len,
							 norm_query, norm_query_len);

	pfree(norm_query);
}

/*
 * ExecutorStart hook: start up tracking if needed
 */
static void
pgsm_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
#if PG_VERSION_NUM >= 190000

	/*
	 * Query-level instrumentation is allocated by ExecutorStart based on
	 * query_instr_options since PostgreSQL 19.  Request all summary
	 * instrumentation (timing, buffers and WAL) before starting the executor.
	 */
	if (pgsm_enabled(nesting_level) && queryDesc->plannedstmt->queryId != INT64CONST(0))
		queryDesc->query_instr_options |= INSTRUMENT_ALL;
#endif

	if (prev_ExecutorStart)
		prev_ExecutorStart(queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);

	/*
	 * If query has queryId zero, don't track it.  This prevents double
	 * counting of optimizable statements that are directly contained in
	 * utility statements.
	 */
	if (pgsm_enabled(nesting_level) &&
		queryDesc->plannedstmt->queryId != INT64CONST(0))
	{
		pgsm_create_query_exec(queryDesc);

#if PG_VERSION_NUM < 190000

		/*
		 * Set up to track total elapsed time in ExecutorRun.  Make sure the
		 * space is allocated in the per-query context so it will go away at
		 * ExecutorEnd.
		 */
		if (queryDesc->totaltime == NULL)
		{
			MemoryContext oldcxt;

			oldcxt = MemoryContextSwitchTo(queryDesc->estate->es_query_cxt);
			queryDesc->totaltime = InstrAlloc(1, INSTRUMENT_ALL, false);
			MemoryContextSwitchTo(oldcxt);
		}
#endif
	}
}

/*
 * ExecutorRun hook: track nesting depth, the running statement and CPU time
 */
static void
#if PG_VERSION_NUM >= 180000
pgsm_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
#else
pgsm_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count,
				 bool execute_once)
#endif
{
	pgsmQueryExec *query_exec = pgsm_find_query_exec(queryDesc);
	struct rusage rusage_start;
	pgsmRunningStmt running;

	bool		track_running = (pgsm_track == PGSM_TRACK_ALL) &&
		!IsParallelWorker() &&
		(queryDesc->plannedstmt->queryId != INT64CONST(0));

	if (track_running)
	{
		/*
		 * Some statements may free their source text while running, so we
		 * need to make a local copy of it.
		 */
		running.queryid = queryDesc->plannedstmt->queryId;
		running.query_text = pnstrdup(queryDesc->sourceText,
									  (Size) pgsm_query_max_len + MAX_MULTIBYTE_CHAR_LEN);
		running.nesting_level = nesting_level;
		running.prev = running_stmt;
		running_stmt = &running;
	}

	nesting_level++;
	PG_TRY();
	{
		if (query_exec)
			getrusage(RUSAGE_SELF, &rusage_start);

		if (prev_ExecutorRun)
		{
#if PG_VERSION_NUM >= 180000
			prev_ExecutorRun(queryDesc, direction, count);
#else
			prev_ExecutorRun(queryDesc, direction, count, execute_once);
#endif
		}
		else
		{
#if PG_VERSION_NUM >= 180000
			standard_ExecutorRun(queryDesc, direction, count);
#else
			standard_ExecutorRun(queryDesc, direction, count, execute_once);
#endif
		}

		if (query_exec)
			pgsm_add_cpu_time(&query_exec->stats.sysinfo, &rusage_start);
	}
	PG_FINALLY();
	{
		nesting_level--;
		if (track_running)
		{
			running_stmt = running.prev;
			pfree(running.query_text);
		}
	}
	PG_END_TRY();
}

/*
 * ExecutorFinish hook: track nesting depth and CPU time
 */
static void
pgsm_ExecutorFinish(QueryDesc *queryDesc)
{
	pgsmQueryExec *query_exec = pgsm_find_query_exec(queryDesc);

	nesting_level++;

	PG_TRY();
	{
		struct rusage rusage_start;

		if (query_exec)
			getrusage(RUSAGE_SELF, &rusage_start);

		if (prev_ExecutorFinish)
			prev_ExecutorFinish(queryDesc);
		else
			standard_ExecutorFinish(queryDesc);

		if (query_exec)
			pgsm_add_cpu_time(&query_exec->stats.sysinfo, &rusage_start);
	}
	PG_FINALLY();
	{
		nesting_level--;
	}
	PG_END_TRY();
}

static char *
pgsm_explain(QueryDesc *queryDesc)
{
	ExplainState *es = NewExplainState();

	es->buffers = false;
	es->analyze = false;
	es->verbose = false;
	es->costs = false;
	es->format = EXPLAIN_FORMAT_TEXT;

	ExplainBeginOutput(es);
	ExplainPrintPlan(es, queryDesc);
	ExplainEndOutput(es);

	if (es->str->len > 0 && es->str->data[es->str->len - 1] == '\n')
		es->str->data[--es->str->len] = '\0';
	return es->str->data;
}

/*
 * ExecutorEnd hook: store results if needed
 */
static void
pgsm_ExecutorEnd(QueryDesc *queryDesc)
{
	pgsmQueryExec *query_exec = pgsm_find_query_exec(queryDesc);

	if (query_exec && pgsm_query_instr(queryDesc) && pgsm_enabled(nesting_level))
	{
		PlanInfo	plan_info;
		PlanInfo   *plan_ptr = NULL;
		pgsmQueryStats *stats = &query_exec->stats;

		/* Extract the plan information in case of SELECT statement */
		if (queryDesc->operation == CMD_SELECT && pgsm_enable_query_plan)
		{
			int			plan_len;
			MemoryContext oldctx;
			char	   *plan_text;

			/*
			 * Run explain in a per query context so that there's no memory
			 * leak when executor ends.
			 */
			oldctx = MemoryContextSwitchTo(queryDesc->estate->es_query_cxt);
			plan_text = pgsm_explain(queryDesc);
			MemoryContextSwitchTo(oldctx);

			plan_len = strlcpy(plan_info.plan_text, plan_text, PLAN_TEXT_LEN);
			plan_info.plan_len = plan_len < PLAN_TEXT_LEN ? plan_len : PLAN_TEXT_LEN - 1;
			plan_info.planid = pgsm_hash_string(plan_info.plan_text, plan_info.plan_len);
			plan_ptr = &plan_info;
			stats->key.planid = plan_info.planid;
		}

#if PG_VERSION_NUM < 190000

		/*
		 * Make sure stats accumulation is done.  (Note: it's okay if several
		 * levels of hook all do this.)  In PG 19+ the query-level
		 * instrumentation is finalized by the executor itself.
		 */
		InstrEndLoop(queryDesc->totaltime);
#endif

		pgsm_update_query_stats(stats,
								0,	/* plancalls */
								0,	/* plan_total_time */
#if PG_VERSION_NUM >= 190000
								INSTR_TIME_GET_MILLISEC(queryDesc->query_instr->total), /* exec_total_time */
#else
								queryDesc->totaltime->total * 1000.0,	/* exec_total_time */
#endif
								queryDesc->estate->es_processed,	/* rows */
								&pgsm_query_instr(queryDesc)->bufusage, /* bufusage */
								&pgsm_query_instr(queryDesc)->walusage, /* walusage */
#if PG_VERSION_NUM >= 150000
								queryDesc->estate->es_jit ? &queryDesc->estate->es_jit->instr : NULL,	/* jitusage */
#else
								NULL,
#endif
#if PG_VERSION_NUM >= 180000
								queryDesc->estate->es_parallel_workers_to_launch,	/* parallel_workers_to_launch */
								queryDesc->estate->es_parallel_workers_launched,	/* parallel_workers_launched */
#else
								0,	/* parallel_workers_to_launch */
								0,	/* parallel_workers_launched */
#endif
#if PG_VERSION_NUM >= 190000
								queryDesc->plannedstmt->planOrigin);	/* plan_origin */
#else
								0); /* plan_origin */
#endif

		pgsm_store(stats, plan_ptr, NULL);
	}

	if (prev_ExecutorEnd)
		prev_ExecutorEnd(queryDesc);
	else
		standard_ExecutorEnd(queryDesc);

	num_relations = 0;
}

static bool
#if PG_VERSION_NUM >= 160000
pgsm_ExecutorCheckPerms(List *rangeTable, List *rtePermInfos, bool ereport_on_violation)
#else
pgsm_ExecutorCheckPerms(List *rangeTable, bool ereport_on_violation)
#endif
{
	ListCell   *lr;
	Oid			reloids[REL_LST];

	num_relations = 0;

	foreach(lr, rangeTable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lr);
		bool		found = false;
		char	   *namespace_name;
		char	   *relation_name;

		/*
		 * Report only RTEs that name a real, permission-checked object: plain
		 * relations, and the subquery RTEs that were once relations (views
		 * and property graphs).  In PG16+ that set is exactly the RTEs
		 * carrying a perminfoindex (see the assertion in
		 * ExecCheckPermissions).
		 */
#if PG_VERSION_NUM >= 160000
		if (rte->perminfoindex == 0)
#else
		if (rte->rtekind != RTE_RELATION)
#endif
			continue;

		/* Skip duplicates */
		for (int i = 0; i < num_relations; i++)
		{
			if (reloids[i] == rte->relid)
			{
				found = true;
				break;
			}
		}
		if (found)
			continue;

		reloids[num_relations] = rte->relid;

		namespace_name = get_namespace_name(get_rel_namespace(rte->relid));
		relation_name = get_rel_name(rte->relid);

		if (rte->relkind == RELKIND_VIEW)
			snprintf(relations[num_relations], REL_LEN, "%s.%s*", namespace_name, relation_name);
		else
			snprintf(relations[num_relations], REL_LEN, "%s.%s", namespace_name, relation_name);

		num_relations++;

		/* Only save the first REL_LST number of relations */
		if (num_relations == REL_LST)
			break;
	}

	if (prev_ExecutorCheckPerms_hook)
#if PG_VERSION_NUM >= 160000
		return prev_ExecutorCheckPerms_hook(rangeTable, rtePermInfos, ereport_on_violation);
#else
		return prev_ExecutorCheckPerms_hook(rangeTable, ereport_on_violation);
#endif

	return true;
}

static PlannedStmt *
#if PG_VERSION_NUM >= 190000
pgsm_planner_hook(Query *parse, const char *query_string, int cursorOptions, ParamListInfo boundParams, ExplainState *es)
#else
pgsm_planner_hook(Query *parse, const char *query_string, int cursorOptions, ParamListInfo boundParams)
#endif
{
	PlannedStmt *result;
	int64		queryId = parse->queryId;

	/*
	 * We can't process the query if no query_string is provided, as
	 * pgsm_store needs it.  We also ignore query without queryid, as it would
	 * be treated as a utility statement, which may not be the case.
	 *
	 * Note that planner_hook can be called from the planner itself, so we
	 * have a specific nesting level for the planner.  However, utility
	 * commands containing optimizable statements can also call the planner,
	 * same for regular DML (for instance for underlying foreign key queries).
	 * So testing the planner nesting level only is not enough to detect real
	 * top level planner call.
	 */

	bool		enabled;
#if PG_VERSION_NUM >= 170000
	enabled = pgsm_enabled(nesting_level);
#else
	enabled = pgsm_enabled(plan_nested_level + nesting_level);
#endif

	if (enabled && pgsm_track_planning && query_string && queryId != INT64CONST(0))
	{
		pgsmPlannedStmt *planned;
		instr_time	start;
		instr_time	duration;
		BufferUsage bufusage_start;
		WalUsage	walusage_start;

		/* We need to track buffer usage as the planner can access them. */
		bufusage_start = pgBufferUsage;

		/*
		 * Similarly the planner could write some WAL records in some cases
		 * (e.g. setting a hint bit with those being WAL-logged)
		 */
		walusage_start = pgWalUsage;
		INSTR_TIME_SET_CURRENT(start);

#if PG_VERSION_NUM >= 170000
		nesting_level++;
#else
		plan_nested_level++;
#endif
		PG_TRY();
		{
			/*
			 * If there is a previous installed hook, then assume it's going
			 * to call standard_planner() function, otherwise we call the
			 * function here. This is to avoid calling standard_planner()
			 * function twice, since it modifies the first argument (Query *),
			 * the second call would trigger an assertion failure.
			 */
			if (planner_hook_next)
#if PG_VERSION_NUM >= 190000
				result = planner_hook_next(parse, query_string, cursorOptions, boundParams, es);
			else
				result = standard_planner(parse, query_string, cursorOptions, boundParams, es);
#else
				result = planner_hook_next(parse, query_string, cursorOptions, boundParams);
			else
				result = standard_planner(parse, query_string, cursorOptions, boundParams);
#endif
		}
		PG_FINALLY();
		{
#if PG_VERSION_NUM >= 170000
			nesting_level--;
#else
			plan_nested_level--;
#endif
		}
		PG_END_TRY();

		INSTR_TIME_SET_CURRENT(duration);
		INSTR_TIME_SUBTRACT(duration, start);

		planned = pgsm_find_planned_stmt(queryId, GetUserId());
		if (planned == NULL)
			planned = pgsm_add_planned_stmt(queryId, GetUserId());

		planned->plancalls++;
		planned->plan_total_time += INSTR_TIME_GET_MILLISEC(duration);
		BufferUsageAccumDiff(&planned->bufusage, &pgBufferUsage, &bufusage_start);
		WalUsageAccumDiff(&planned->walusage, &pgWalUsage, &walusage_start);
	}
	else
	{
		/*
		 * Even though we're not tracking plan time for this statement, we
		 * must still increment the nesting level, to ensure that functions
		 * evaluated during planning are not seen as top-level calls.
		 *
		 * If there is a previous installed hook, then assume it's going to
		 * call standard_planner() function, otherwise we call the function
		 * here. This is to avoid calling standard_planner() function twice,
		 * since it modifies the first argument (Query *), the second call
		 * would trigger an assertion failure.
		 */

#if PG_VERSION_NUM >= 170000
		nesting_level++;
#else
		plan_nested_level++;
#endif
		PG_TRY();
		{
			if (planner_hook_next)
#if PG_VERSION_NUM >= 190000
				result = planner_hook_next(parse, query_string, cursorOptions, boundParams, es);
			else
				result = standard_planner(parse, query_string, cursorOptions, boundParams, es);
#else
				result = planner_hook_next(parse, query_string, cursorOptions, boundParams);
			else
				result = standard_planner(parse, query_string, cursorOptions, boundParams);
#endif
		}
		PG_FINALLY();
		{
#if PG_VERSION_NUM >= 170000
			nesting_level--;
#else
			plan_nested_level--;
#endif
		}
		PG_END_TRY();

	}
	return result;
}

/*
 * ProcessUtility hook
 */
static void
pgsm_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
					bool readOnlyTree,
					ProcessUtilityContext context,
					ParamListInfo params, QueryEnvironment *queryEnv,
					DestReceiver *dest,
					QueryCompletion *qc)

{
	Node	   *parsetree = pstmt->utilityStmt;
	int64		queryId = pstmt->queryId;
	bool		enabled = pgsm_track_utility && pgsm_enabled(nesting_level);

	/*
	 * Force utility statements to get queryId zero.  We do this even in cases
	 * where the statement contains an optimizable statement for which a
	 * queryId could be derived (such as EXPLAIN or DECLARE CURSOR).  For such
	 * cases, runtime control will first go through ProcessUtility and then
	 * the executor, and we don't want the executor hooks to do anything,
	 * since we are already measuring the statement's costs at the utility
	 * level.
	 */
	if (enabled)
		pstmt->queryId = INT64CONST(0);

	/*
	 * If it's an EXECUTE statement, we don't track it and don't increment the
	 * nesting level.  This allows the cycles to be charged to the underlying
	 * PREPARE instead (by the Executor hooks), which is much more useful.
	 *
	 * We also don't track execution of PREPARE.  If we did, we would get one
	 * hash table entry for the PREPARE (with hash calculated from the query
	 * string), and then a different one with the same query string (but hash
	 * calculated from the query tree) would be used to accumulate costs of
	 * ensuing EXECUTEs.  This would be confusing.  Since PREPARE doesn't
	 * actually run the planner (only parse+rewrite), its costs are generally
	 * pretty negligible and it seems okay to just ignore it.
	 *
	 * Likewise, we don't track execution of DEALLOCATE.
	 */
	if (enabled &&
		!IsA(parsetree, ExecuteStmt) &&
		!IsA(parsetree, PrepareStmt) &&
		!IsA(parsetree, DeallocateStmt))
	{
		instr_time	start;
		instr_time	duration;
		uint64		rows;
		struct rusage rusage_start;
		BufferUsage bufusage;
		BufferUsage bufusage_start;
		WalUsage	walusage;
		WalUsage	walusage_start;
		pgsmQueryStats stats = {0};

		pgsm_fill_query_stats(&stats, queryId, pstmt->commandType);

		/*
		 * This has to be done before the statement runs, as it may cleanup
		 * the memory context that stores the list of analyzed statements.
		 */
		pgsm_set_query_text(&stats, CurrentMemoryContext, queryString,
							pstmt->stmt_location, pstmt->stmt_len);

		getrusage(RUSAGE_SELF, &rusage_start);
		bufusage_start = pgBufferUsage;
		walusage_start = pgWalUsage;
		INSTR_TIME_SET_CURRENT(start);
		nesting_level++;

		PG_TRY();
		{
			if (prev_ProcessUtility)
				prev_ProcessUtility(pstmt, queryString,
									readOnlyTree,
									context, params, queryEnv,
									dest,
									qc);
			else
				standard_ProcessUtility(pstmt, queryString,
										readOnlyTree,
										context, params, queryEnv,
										dest,
										qc);
		}
		PG_FINALLY();
		{
			nesting_level--;
		}
		PG_END_TRY();

		/*
		 * CAUTION: do not access the *pstmt data structure again below here.
		 * If it was a ROLLBACK or similar, that data structure may have been
		 * freed.  We must copy everything we still need into local variables,
		 * which we did above.
		 *
		 * For the same reason, we can't risk restoring pstmt->queryId to its
		 * former value, which'd otherwise be a good idea.
		 */

		pgsm_add_cpu_time(&stats.sysinfo, &rusage_start);

		INSTR_TIME_SET_CURRENT(duration);
		INSTR_TIME_SUBTRACT(duration, start);

		rows = (qc && (qc->commandTag == CMDTAG_COPY ||
					   qc->commandTag == CMDTAG_FETCH ||
					   qc->commandTag == CMDTAG_SELECT ||
					   qc->commandTag == CMDTAG_REFRESH_MATERIALIZED_VIEW))
			? qc->nprocessed
			: 0;

		/* calc differences of WAL counters. */
		memset(&walusage, 0, sizeof(WalUsage));
		WalUsageAccumDiff(&walusage, &pgWalUsage, &walusage_start);

		/* calc differences of buffer counters. */
		memset(&bufusage, 0, sizeof(BufferUsage));
		BufferUsageAccumDiff(&bufusage, &pgBufferUsage, &bufusage_start);

		pgsm_update_query_stats(&stats,
								0,	/* plancalls */
								0,	/* plan_total_time */
								INSTR_TIME_GET_MILLISEC(duration),	/* exec_total_time */
								rows,	/* rows */
								&bufusage,	/* bufusage */
								&walusage,	/* walusage */
								NULL,	/* jitusage */
								0,	/* parallel_workers_to_launch */
								0,	/* parallel_workers_launched */
								0); /* plan_origin */

		pgsm_store(&stats, NULL, NULL);

		pfree(stats.query);
		if (stats.comments)
			pfree(stats.comments);
	}
	else
	{
		/*
		 * Even though we're not tracking execution time for this statement,
		 * we must still increment the nesting level, to ensure that functions
		 * evaluated within it are not seen as top-level calls.  But don't do
		 * so for EXECUTE; that way, when control reaches pgss_planner or
		 * pgss_ExecutorStart, we will treat the costs as top-level if
		 * appropriate.  Likewise, don't bump for PREPARE, so that parse
		 * analysis will treat the statement as top-level if appropriate.
		 *
		 * Likewise, we don't track execution of DEALLOCATE.
		 *
		 * To be absolutely certain we don't mess up the nesting level,
		 * evaluate the bump_level condition just once.
		 */

#if PG_VERSION_NUM >= 170000
		bool		bump_level =
			!IsA(parsetree, ExecuteStmt) &&
			!IsA(parsetree, PrepareStmt) &&
			!IsA(parsetree, DeallocateStmt);

		if (bump_level)
			nesting_level++;

		PG_TRY();
		{
#endif
			if (prev_ProcessUtility)
				prev_ProcessUtility(pstmt, queryString,
									readOnlyTree,
									context, params, queryEnv,
									dest,
									qc);
			else
				standard_ProcessUtility(pstmt, queryString,
										readOnlyTree,
										context, params, queryEnv,
										dest,
										qc);

#if PG_VERSION_NUM >= 170000
		}
		PG_FINALLY();
		{
			if (bump_level)
				nesting_level--;
		}
		PG_END_TRY();
#endif
	}
}

/*
 * Given an arbitrarily long query string, produce a hash for the purposes of
 * identifying the query, without normalizing constants.  Used when hashing
 * utility statements.
 */
static int64
pgsm_hash_string(const char *str, int len)
{
	return (int64) hash_bytes_extended((const unsigned char *) str, len, 0);
}

/*
 * Set backend-level cached information.
 */
static void
pgsm_set_cached_info(void)
{
	if (client_ip == PGSM_INVALID_IP)
		client_ip = pg_get_client_addr();

	if (datname[0] == '\0' && IsTransactionState())
	{
		char	   *name = get_database_name(MyDatabaseId);

		if (name)
		{
			strlcpy(datname, name, NAMEDATALEN);
			pfree(name);
		}
	}
}

/*
 * Implements accidental behaviour for legacy reasons and only really supports
 * IPv4 addresses.
 *
 * - Returns the IP address for IPv4
 * - Returns 127.0.0.1 for UNIX sockets
 * - Returns 127.0.0.1 for background workers
 * - Returns 255.255.255.255 for IPv6 and other types
 */
static uint32
pg_get_client_addr(void)
{
	if (!MyProcPort)
		return ntohl(inet_addr("127.0.0.1"));

	if (MyProcPort->raddr.addr.ss_family == AF_INET)
		return ntohl(((struct sockaddr_in *) &MyProcPort->raddr.addr)->sin_addr.s_addr);
	else if (MyProcPort->raddr.addr.ss_family == AF_UNIX)
		return ntohl(inet_addr("127.0.0.1"));
	else
		return ntohl(INADDR_NONE);
}

static void
pgsm_update_query_stats(pgsmQueryStats *stats,
						int64 plancalls,
						double plan_total_time,
						double exec_total_time,
						uint64 rows,
						const BufferUsage *bufusage,
						const WalUsage *walusage,
						const struct JitInstrumentation *jitusage,
						int parallel_workers_to_launch,
						int parallel_workers_launched,
						int plan_origin)
{
	/*
	 * Only update the totals here, min/max/mean will be computed in
	 * pgsm_merge_stats.
	 */
	stats->plancalls += plancalls;
	stats->plan_total_time += plan_total_time;
	stats->exec_total_time += exec_total_time;

	stats->rows += rows;

	if (bufusage)
	{
		stats->blocks.shared_blks_hit += bufusage->shared_blks_hit;
		stats->blocks.shared_blks_read += bufusage->shared_blks_read;
		stats->blocks.shared_blks_dirtied += bufusage->shared_blks_dirtied;
		stats->blocks.shared_blks_written += bufusage->shared_blks_written;
		stats->blocks.local_blks_hit += bufusage->local_blks_hit;
		stats->blocks.local_blks_read += bufusage->local_blks_read;
		stats->blocks.local_blks_dirtied += bufusage->local_blks_dirtied;
		stats->blocks.local_blks_written += bufusage->local_blks_written;
		stats->blocks.temp_blks_read += bufusage->temp_blks_read;
		stats->blocks.temp_blks_written += bufusage->temp_blks_written;

#if PG_VERSION_NUM >= 170000
		stats->blocks.shared_blk_read_time += INSTR_TIME_GET_MILLISEC(bufusage->shared_blk_read_time);
		stats->blocks.shared_blk_write_time += INSTR_TIME_GET_MILLISEC(bufusage->shared_blk_write_time);
		stats->blocks.local_blk_read_time += INSTR_TIME_GET_MILLISEC(bufusage->local_blk_read_time);
		stats->blocks.local_blk_write_time += INSTR_TIME_GET_MILLISEC(bufusage->local_blk_write_time);
#else
		stats->blocks.shared_blk_read_time += INSTR_TIME_GET_MILLISEC(bufusage->blk_read_time);
		stats->blocks.shared_blk_write_time += INSTR_TIME_GET_MILLISEC(bufusage->blk_write_time);
#endif

#if PG_VERSION_NUM >= 150000
		stats->blocks.temp_blk_read_time += INSTR_TIME_GET_MILLISEC(bufusage->temp_blk_read_time);
		stats->blocks.temp_blk_write_time += INSTR_TIME_GET_MILLISEC(bufusage->temp_blk_write_time);
#endif
	}

	if (walusage)
	{
		stats->walusage.wal_records += walusage->wal_records;
		stats->walusage.wal_fpi += walusage->wal_fpi;
		stats->walusage.wal_bytes += walusage->wal_bytes;
#if PG_VERSION_NUM >= 180000
		stats->walusage.wal_buffers_full += walusage->wal_buffers_full;
#endif
	}
	if (jitusage)
	{
		stats->jitinfo.jit_functions += jitusage->created_functions;
		stats->jitinfo.jit_generation_time += INSTR_TIME_GET_MILLISEC(jitusage->generation_counter);

		if (INSTR_TIME_GET_MILLISEC(jitusage->inlining_counter))
			stats->jitinfo.jit_inlining_count++;
		stats->jitinfo.jit_inlining_time += INSTR_TIME_GET_MILLISEC(jitusage->inlining_counter);

		if (INSTR_TIME_GET_MILLISEC(jitusage->optimization_counter))
			stats->jitinfo.jit_optimization_count++;
		stats->jitinfo.jit_optimization_time += INSTR_TIME_GET_MILLISEC(jitusage->optimization_counter);

		if (INSTR_TIME_GET_MILLISEC(jitusage->emission_counter))
			stats->jitinfo.jit_emission_count++;
		stats->jitinfo.jit_emission_time += INSTR_TIME_GET_MILLISEC(jitusage->emission_counter);

#if PG_VERSION_NUM >= 170000
		if (INSTR_TIME_GET_MILLISEC(jitusage->deform_counter))
			stats->jitinfo.jit_deform_count++;
		stats->jitinfo.jit_deform_time += INSTR_TIME_GET_MILLISEC(jitusage->deform_counter);
#endif
	}

	/* parallel worker counters */
	stats->parallel_workers_to_launch += parallel_workers_to_launch;
	stats->parallel_workers_launched += parallel_workers_launched;

	stats->plan_origin = plan_origin;
}

/*
 * Folds one statement's statistics into the aggregated counters of a bucket
 * entry.  The caller must hold the entry mutex.
 */
static void
pgsm_merge_stats(Counters *dst, const pgsmQueryStats *src)
{
	int			index;

	if (src->plancalls > 0)
	{
		dst->plantime.total_time += src->plan_total_time;
		if (dst->plancalls.calls == 0)
		{
			dst->plancalls.calls = src->plancalls;
			dst->plantime.min_time = src->plan_total_time;
			dst->plantime.max_time = src->plan_total_time;
			dst->plantime.mean_time = src->plan_total_time;
		}
		else
		{
			double		old_mean = dst->plantime.mean_time;

			dst->plancalls.calls += src->plancalls;
			dst->plantime.mean_time += (src->plan_total_time - old_mean) / dst->plancalls.calls;
			dst->plantime.sum_var_time += (src->plan_total_time - old_mean) * (src->plan_total_time - dst->plantime.mean_time);

			if (dst->plantime.min_time > src->plan_total_time)
				dst->plantime.min_time = src->plan_total_time;
			if (dst->plantime.max_time < src->plan_total_time)
				dst->plantime.max_time = src->plan_total_time;
		}
	}

	/* exec stats: fold src as a single sample */
	dst->calls.calls += 1;
	dst->time.total_time += src->exec_total_time;
	if (dst->calls.calls == 1)
	{
		dst->time.min_time = src->exec_total_time;
		dst->time.max_time = src->exec_total_time;
		dst->time.mean_time = src->exec_total_time;
	}
	else
	{
		double		old_mean = dst->time.mean_time;

		dst->time.mean_time += (src->exec_total_time - old_mean) / dst->calls.calls;
		dst->time.sum_var_time += (src->exec_total_time - old_mean) * (src->exec_total_time - dst->time.mean_time);

		if (dst->time.min_time > src->exec_total_time)
			dst->time.min_time = src->exec_total_time;
		if (dst->time.max_time < src->exec_total_time)
			dst->time.max_time = src->exec_total_time;
	}

	index = get_histogram_bucket(src->exec_total_time);
	dst->resp_calls[index]++;

	/* additive counters */
	dst->calls.rows += src->rows;

	dst->blocks.shared_blks_hit += src->blocks.shared_blks_hit;
	dst->blocks.shared_blks_read += src->blocks.shared_blks_read;
	dst->blocks.shared_blks_dirtied += src->blocks.shared_blks_dirtied;
	dst->blocks.shared_blks_written += src->blocks.shared_blks_written;
	dst->blocks.local_blks_hit += src->blocks.local_blks_hit;
	dst->blocks.local_blks_read += src->blocks.local_blks_read;
	dst->blocks.local_blks_dirtied += src->blocks.local_blks_dirtied;
	dst->blocks.local_blks_written += src->blocks.local_blks_written;
	dst->blocks.temp_blks_read += src->blocks.temp_blks_read;
	dst->blocks.temp_blks_written += src->blocks.temp_blks_written;

	dst->blocks.shared_blk_read_time += src->blocks.shared_blk_read_time;
	dst->blocks.shared_blk_write_time += src->blocks.shared_blk_write_time;
	dst->blocks.local_blk_read_time += src->blocks.local_blk_read_time;
	dst->blocks.local_blk_write_time += src->blocks.local_blk_write_time;
	dst->blocks.temp_blk_read_time += src->blocks.temp_blk_read_time;
	dst->blocks.temp_blk_write_time += src->blocks.temp_blk_write_time;

	dst->sysinfo.utime += src->sysinfo.utime;
	dst->sysinfo.stime += src->sysinfo.stime;

	dst->walusage.wal_records += src->walusage.wal_records;
	dst->walusage.wal_fpi += src->walusage.wal_fpi;
	dst->walusage.wal_bytes += src->walusage.wal_bytes;
	dst->walusage.wal_buffers_full += src->walusage.wal_buffers_full;

	dst->jitinfo.jit_functions += src->jitinfo.jit_functions;
	dst->jitinfo.jit_generation_time += src->jitinfo.jit_generation_time;
	dst->jitinfo.jit_inlining_count += src->jitinfo.jit_inlining_count;
	dst->jitinfo.jit_inlining_time += src->jitinfo.jit_inlining_time;
	dst->jitinfo.jit_optimization_count += src->jitinfo.jit_optimization_count;
	dst->jitinfo.jit_optimization_time += src->jitinfo.jit_optimization_time;
	dst->jitinfo.jit_emission_count += src->jitinfo.jit_emission_count;
	dst->jitinfo.jit_emission_time += src->jitinfo.jit_emission_time;
	dst->jitinfo.jit_deform_count += src->jitinfo.jit_deform_count;
	dst->jitinfo.jit_deform_time += src->jitinfo.jit_deform_time;

	/* parallel worker counters */
	dst->parallel_workers_to_launch += src->parallel_workers_to_launch;
	dst->parallel_workers_launched += src->parallel_workers_launched;

	/* cached plan origin counters (generic vs custom) */
#if PG_VERSION_NUM >= 190000
	if (src->plan_origin == PLAN_STMT_CACHE_GENERIC)
		dst->generic_plan_calls++;
	else if (src->plan_origin == PLAN_STMT_CACHE_CUSTOM)
		dst->custom_plan_calls++;
#endif
}

static void
pgsm_store_error(const char *query, const ErrorData *edata)
{
	pgsmQueryStats stats = {0};
	ErrorInfo	error;
	int			len = strlen(query);
	char		comments[COMMENTS_LEN] = "";

	if (pgsm_extract_comments)
		extract_query_comments(query, len, comments, sizeof(comments));

	pgsm_fill_query_stats(&stats, pgsm_hash_string(query, len), CMD_UNKNOWN);
	stats.pgsm_query_id = get_pgsm_query_id_hash(query, len);
	stats.query = unconstify(char *, query);
	stats.comments = comments[0] ? comments : NULL;

	error.elevel = edata->elevel;
	strlcpy(error.message, edata->message, ERROR_MESSAGE_LEN);
	strlcpy(error.sqlcode, unpack_sql_state(edata->sqlerrcode), SQLCODE_LEN);

	pgsm_store(&stats, NULL, &error);
}

/*
 * Return pgsm local memory context.
 *
 * This context is used to store data of statements from parse analysis and
 * planning.  It lives till the end of the transaction.
 */
static MemoryContext
pgsm_memory_context(void)
{
	Assert(TopTransactionContext != NULL);

	if (PgsmMemoryContext == NULL)
	{
		/*
		 * We expect top transaction context to be available in any possible
		 * scenario. CurrentMemoryContext here is just a failsafe mechanism,
		 * it should never happen.
		 */
		MemoryContext parent = TopTransactionContext != NULL
			? TopTransactionContext : CurrentMemoryContext;

		PgsmMemoryContext = AllocSetContextCreate(parent,
												  "pg_stat_monitor local store",
												  ALLOCSET_START_SMALL_SIZES);
		MemoryContextRegisterResetCallback(PgsmMemoryContext,
										   &mem_cxt_reset_callback);
		parsed_stmts = NIL;
		planned_stmts = NIL;
	}

	return PgsmMemoryContext;
}

/*
 * Add a new analyzed statement to the backend-local list.
 */
static void
pgsm_add_parsed_stmt(int64 queryid, Oid userid, const char *query_text, int query_len, const char *norm_query, int norm_len)
{
	pgsmParsedStmt *parsed;
	MemoryContext oldctx;

	/*
	 * Records live till the end of the transaction, so keep long transactions
	 * in check: make room by dropping the least recently used record.
	 */
	if (list_length(parsed_stmts) >= PGSM_PARSED_STMTS_MAX)
	{
		parsed = linitial(parsed_stmts);
		parsed_stmts = list_delete_first(parsed_stmts);
		if (parsed->norm_query)
			pfree(parsed->norm_query);
		pfree(parsed);
	}

	/* Create the statement in the pgsm memory context */
	oldctx = MemoryContextSwitchTo(pgsm_memory_context());
	parsed = palloc0_object(pgsmParsedStmt);
	parsed->queryid = queryid;
	parsed->userid = userid;
	parsed->query_hash = pgsm_hash_string(query_text, query_len);
	parsed->pgsm_query_id = get_pgsm_query_id_hash(norm_query, norm_len);
	if (pgsm_normalized_query)
		parsed->norm_query = pgsm_trim_and_copy_query_text(CurrentMemoryContext,
														   norm_query, norm_len);
	parsed_stmts = lappend(parsed_stmts, parsed);
	MemoryContextSwitchTo(oldctx);
}

/*
 * Set the query text, comments and pgsm_query_id of an execution.  The texts
 * are copied to the specified memory context.
 *
 * The statement is at location and len of source_text, as the plan has them.
 * Its query id and user must be already set in stats.
 *
 * Statements produced by rewrite rules have the query id of the original
 * statement, but not its location.  Like pg_stat_statements, we find the
 * normalized text by query id, and report the whole source string if there
 * is none.
 */
static void
pgsm_set_query_text(pgsmQueryStats *stats, MemoryContext cxt, const char *source_text, int location, int len)
{
	bool		has_location = location >= 0;
	const char *query_text = CleanQuerytext(source_text, &location, &len);
	pgsmParsedStmt *parsed;

	parsed = pgsm_find_parsed_stmt(stats->key.queryid, stats->key.userid,
								   has_location ? query_text : NULL, len);

	if (parsed)
		stats->pgsm_query_id = parsed->pgsm_query_id;
	else
		stats->pgsm_query_id = get_pgsm_query_id_hash(query_text, len);

	if (parsed && parsed->norm_query)
		stats->query = MemoryContextStrdup(cxt, parsed->norm_query);
	else
		stats->query = pgsm_trim_and_copy_query_text(cxt, query_text, len);

	if (pgsm_extract_comments)
		stats->comments = pgsm_trim_and_copy_query_comments(cxt, query_text, len);
}

/*
 * Trim query text up to pgsm_query_max_len and copy it to the specified memory context.
 */
static char *
pgsm_trim_and_copy_query_text(MemoryContext cxt, const char *query_text, int query_len)
{
	char	   *query;

	if (query_len > pgsm_query_max_len)
		query_len = pg_mbcliplen(query_text, query_len, pgsm_query_max_len);

	query = MemoryContextAlloc(cxt, query_len + 1);
	memcpy(query, query_text, query_len);
	query[query_len] = '\0';

	return query;
}

/*
 * Extract query comments, trim them if necessary, and copy to the specified memory context.
 */
static char *
pgsm_trim_and_copy_query_comments(MemoryContext cxt, const char *query_text, int query_len)
{
	char		buf[COMMENTS_LEN];

	extract_query_comments(query_text, query_len, buf, sizeof(buf));
	if (buf[0] == '\0')
		return NULL;

	return MemoryContextStrdup(cxt, buf);
}

/*
 * Find an analyzed statement by query id, user and query text.
 *
 * Without the query text (NULL), the most recently used record of the
 * statement is returned.  Returns NULL if not found.
 */
static pgsmParsedStmt *
pgsm_find_parsed_stmt(int64 queryid, Oid userid, const char *query_text, int query_len)
{
	int64		query_hash = 0;
	bool		hashed = false;

	/* Search from the end: the most recently used records are there */
	for (int i = list_length(parsed_stmts) - 1; i >= 0; i--)
	{
		pgsmParsedStmt *parsed = list_nth(parsed_stmts, i);

		if (parsed->queryid != queryid || parsed->userid != userid)
			continue;

		if (query_text != NULL)
		{
			/* Hash the text only when there is something to compare with */
			if (!hashed)
			{
				query_hash = pgsm_hash_string(query_text, query_len);
				hashed = true;
			}

			if (parsed->query_hash != query_hash)
				continue;
		}

		/*
		 * Move the record to the end of the list, so that eviction drops
		 * records that weren't used for the longest time.
		 */
		if (i != list_length(parsed_stmts) - 1)
		{
			parsed_stmts = list_delete_nth_cell(parsed_stmts, i);
			parsed_stmts = lappend(parsed_stmts, parsed);
		}

		return parsed;
	}

	return NULL;
}

/*
 * Add planning counters of a statement to the backend-local list.
 */
static pgsmPlannedStmt *
pgsm_add_planned_stmt(int64 queryid, Oid userid)
{
	pgsmPlannedStmt *planned;
	MemoryContext oldctx;

	/*
	 * Statements can be planned without being executed, e.g. PL/pgSQL simple
	 * expressions, and their counters stay till the end of the transaction.
	 * Keep long transactions in check: make room by dropping the oldest
	 * counters.
	 */
	if (list_length(planned_stmts) >= PGSM_PLANNED_STMTS_MAX)
	{
		planned = linitial(planned_stmts);
		planned_stmts = list_delete_first(planned_stmts);
		pfree(planned);
	}

	oldctx = MemoryContextSwitchTo(pgsm_memory_context());
	planned = palloc0_object(pgsmPlannedStmt);
	planned->queryid = queryid;
	planned->userid = userid;
	planned_stmts = lappend(planned_stmts, planned);
	MemoryContextSwitchTo(oldctx);

	return planned;
}

/*
 * Find planning counters of a statement by query id and user.
 * Returns NULL if not found.
 */
static pgsmPlannedStmt *
pgsm_find_planned_stmt(int64 queryid, Oid userid)
{
	/* Search from the end: usually it's the statement just planned */
	for (int i = list_length(planned_stmts) - 1; i >= 0; i--)
	{
		pgsmPlannedStmt *planned = list_nth(planned_stmts, i);

		if (planned->queryid == queryid && planned->userid == userid)
			return planned;
	}

	return NULL;
}

/*
 * Remove planning counters of a statement from the backend-local list.
 */
static void
pgsm_delete_planned_stmt(pgsmPlannedStmt *planned)
{
	planned_stmts = list_delete_ptr(planned_stmts, planned);
	pfree(planned);
}

/*
 * Populate non-counter fields of a pgsmQueryStats, except for the query text,
 * comments and pgsm_query_id.
 */
static void
pgsm_fill_query_stats(pgsmQueryStats *stats, int64 queryid, CmdType cmd_type)
{
	int			sec_ctx;

	pgsm_set_cached_info();

	/*
	 * Get the user ID. Let's use this instead of GetUserID as this won't
	 * throw an assertion in case of an error.
	 */
	GetUserIdAndSecContext(&stats->key.userid, &sec_ctx);

	if (application_name)
		strlcpy(stats->appname, application_name, NAMEDATALEN);
	else
		stats->appname[0] = '\0';

	stats->username[0] = '\0';
	if (IsTransactionState())
	{
		char	   *username = GetUserNameFromId(stats->key.userid, true);

		if (username)
		{
			strlcpy(stats->username, username, NAMEDATALEN);
			pfree(username);
		}
	}

	stats->key.appid = pgsm_hash_string(stats->appname, strlen(stats->appname));
	stats->key.ip = client_ip;
	stats->key.planid = 0;
	stats->key.dbid = MyDatabaseId;
	stats->key.queryid = queryid;
	stats->key.parentid = 0;

	stats->cmd_type = cmd_type;

#if PG_VERSION_NUM >= 170000
	stats->key.toplevel = (nesting_level == 0);
#else
	stats->key.toplevel = (nesting_level + plan_nested_level == 0);
#endif
}

/*
 * Start tracking an execution.
 */
static void
pgsm_create_query_exec(QueryDesc *queryDesc)
{
	MemoryContext cxt = queryDesc->estate->es_query_cxt;
	MemoryContextCallback *cb;
	pgsmQueryExec *query_exec;
	pgsmPlannedStmt *planned;

	/* Allocate memory for callback first */
	cb = MemoryContextAlloc(cxt, sizeof(MemoryContextCallback));

	query_exec = hash_search(query_exec_hash, &queryDesc, HASH_ENTER, NULL);

	/* Cleanup entry once associated execution context goes away */
	cb->func = pgsm_query_exec_cleanup_callback;
	cb->arg = queryDesc;
	MemoryContextRegisterResetCallback(cxt, cb);

	memset(&query_exec->stats, 0, sizeof(pgsmQueryStats));
	pgsm_fill_query_stats(&query_exec->stats,
						  queryDesc->plannedstmt->queryId,
						  queryDesc->operation);
	pgsm_set_query_text(&query_exec->stats, cxt, queryDesc->sourceText,
						queryDesc->plannedstmt->stmt_location,
						queryDesc->plannedstmt->stmt_len);

	/* Claim the planning counters */
	planned = pgsm_find_planned_stmt(queryDesc->plannedstmt->queryId,
									 GetUserId());
	if (planned != NULL)
	{
		pgsm_update_query_stats(&query_exec->stats,
								planned->plancalls, /* plancalls */
								planned->plan_total_time,	/* plan_total_time */
								0,	/* exec_total_time */
								0,	/* rows */
								&planned->bufusage, /* bufusage */
								&planned->walusage, /* walusage */
								NULL,	/* jitusage */
								0,	/* parallel_workers_to_launch */
								0,	/* parallel_workers_launched */
								0); /* plan_origin */
		pgsm_delete_planned_stmt(planned);
	}
}

/*
 * Find an execution.  Returns NULL if the execution is not tracked.
 */
static pgsmQueryExec *
pgsm_find_query_exec(QueryDesc *queryDesc)
{
	return hash_search(query_exec_hash, &queryDesc, HASH_FIND, NULL);
}

/*
 * Cleanup callback for an execution that removes it from the hash.
 */
static void
pgsm_query_exec_cleanup_callback(void *arg)
{
	QueryDesc  *queryDesc = (QueryDesc *) arg;

	hash_search(query_exec_hash, &queryDesc, HASH_REMOVE, NULL);
}

/*
 * Add the CPU time used since rusage_start.
 */
static void
pgsm_add_cpu_time(SysInfo *sys_info, const struct rusage *rusage_start)
{
	struct rusage rusage_end;

	getrusage(RUSAGE_SELF, &rusage_end);
	sys_info->utime += time_diff(rusage_end.ru_utime, rusage_start->ru_utime);
	sys_info->stime += time_diff(rusage_end.ru_stime, rusage_start->ru_stime);
}

static void
pgsm_cleanup_callback(void *arg)
{
	PgsmMemoryContext = NULL;
	parsed_stmts = NIL;
	planned_stmts = NIL;
}

/*
 * Store some statistics for a statement.
 */
static void
pgsm_store(const pgsmQueryStats *stats, const PlanInfo *plan_info,
		   const ErrorInfo *error)
{
	pgsmEntry  *entry;
	pgsmSharedState *pgsm;
	bool		found;
	pgsmHashKey key = stats->key;
	char	   *query = stats->query;
	const char *parent_query = NULL;
	dsa_pointer parent_query_pointer = InvalidDsaPointer;
	dsa_area   *query_dsa_area = NULL;

	/* Safety check... */
	if (!IsSystemInitialized())
		return;

	/*
	 * Nothing to do if compute_query_id isn't enabled and no other module
	 * computed a query identifier.
	 */
	if (key.queryid == INT64CONST(0))
		return;

	pgsm = pgsm_get_ss();

	key.bucket_id = get_next_wbucket(pgsm);

	/* Let's do all the leg work here before we acquire any locks */

	/* Update parent id if needed */
	if (pgsm_track == PGSM_TRACK_ALL && running_stmt != NULL &&
		running_stmt->nesting_level == nesting_level - 1)
	{
		key.parentid = running_stmt->queryid;
		parent_query = running_stmt->query_text;
	}
	else
	{
		key.parentid = INT64CONST(0);
	}

	/*
	 * Acquire a share lock to start with. We'd have to acquire exclusive if
	 * we need to create the entry.
	 */
	pgsm_lock_aquire(pgsm, LW_SHARED);
	entry = (pgsmEntry *) hash_search(get_pgsmHash(), &key, HASH_FIND, &found);

	if (!entry)
	{
		dsa_pointer dsa_query_pointer;
		char	   *query_buff;
		int			query_len = strlen(query);

		/* New query, truncate length if necessary. */
		if (query_len > pgsm_query_max_len)
			query_len = pg_mbcliplen(query, query_len, pgsm_query_max_len);

		/* Save the query text in raw dsa area */
		query_dsa_area = get_dsa_area_for_query_text();
		dsa_query_pointer = dsa_allocate_extended(query_dsa_area, query_len + 1, DSA_ALLOC_NO_OOM);
		if (!DsaPointerIsValid(dsa_query_pointer))
		{
			pgsm_lock_release(pgsm);
			return;
		}

		/*
		 * Get the memory address from DSA pointer and copy the query text in
		 * local variable
		 */
		query_buff = dsa_get_address(query_dsa_area, dsa_query_pointer);
		memcpy(query_buff, query, query_len);
		query_buff[query_len] = '\0';

		pgsm_lock_release(pgsm);
		pgsm_lock_aquire(pgsm, LW_EXCLUSIVE);

		/* OK to create a new hashtable entry */
		entry = hash_entry_alloc(pgsm, &key);

		if (entry == NULL)
		{
			pgsm_lock_release(pgsm);

			dsa_free(query_dsa_area, dsa_query_pointer);

			/*
			 * Out of memory; report only if the state has changed now.
			 * Otherwise we risk filling up the log file with these message.
			 */
			if (!pgsm->pgsm_oom)
			{
				pgsm->pgsm_oom = true;

				disable_error_capture = true;
				ereport(WARNING,
						errcode(ERRCODE_OUT_OF_MEMORY),
						errmsg("[pg_stat_monitor] pgsm_store: Hash table is out of memory and can no longer store queries!"),
						errdetail("You may reset the view or when the buckets are deallocated, pg_stat_monitor will resume saving "
								  "queries. Alternatively, try increasing the value of pg_stat_monitor.pgsm_max."));
				disable_error_capture = false;
			}

			return;
		}
		else
		{
			/* If we got a new entry, reset the oom value false */
			pgsm->pgsm_oom = false;
		}

		/* If we already have the pointer set, free this one */
		if (DsaPointerIsValid(entry->query))
			dsa_free(query_dsa_area, dsa_query_pointer);
		else
			entry->query = dsa_query_pointer;

		entry->pgsm_query_id = stats->pgsm_query_id;
		entry->counters.info.cmd_type = stats->cmd_type;

		strlcpy(entry->datname, datname, sizeof(entry->datname));
		strlcpy(entry->username, stats->username, sizeof(entry->username));
	}

	/*
	 * If the statement has a parent, copy the parent query text into the dsa
	 * area before taking the entry mutex.  dsa_allocate() acquires an LWLock
	 * internally, and an LWLock must never be acquired while holding a
	 * spinlock.
	 */
	if (key.parentid != INT64CONST(0) && parent_query && parent_query[0] &&
		!DsaPointerIsValid(entry->counters.info.parent_query))
	{
		int			parent_query_len = strlen(parent_query);

		/* Truncate length if necessary */
		if (parent_query_len > pgsm_query_max_len)
			parent_query_len = pg_mbcliplen(parent_query, parent_query_len,
											pgsm_query_max_len);

		query_dsa_area = get_dsa_area_for_query_text();

		/*
		 * Use dsa_allocate_extended with DSA_ALLOC_NO_OOM flag, as we don't
		 * want to get an error if memory allocation fails.
		 */
		parent_query_pointer = dsa_allocate_extended(query_dsa_area,
													 parent_query_len + 1,
													 DSA_ALLOC_NO_OOM);

		if (DsaPointerIsValid(parent_query_pointer))
		{
			char	   *parent_query_buff = dsa_get_address(query_dsa_area,
															parent_query_pointer);

			memcpy(parent_query_buff, parent_query, parent_query_len);
			parent_query_buff[parent_query_len] = '\0';
		}
	}

	SpinLockAcquire(&entry->counters_lock);

	pgsm_merge_stats(&entry->counters, stats);

	/* copy the query metadata once */
	if (plan_info && !entry->counters.planinfo.plan_text[0])
	{
		entry->counters.planinfo.planid = plan_info->planid;
		entry->counters.planinfo.plan_len = plan_info->plan_len;
		strlcpy(entry->counters.planinfo.plan_text, plan_info->plan_text, PLAN_TEXT_LEN);
	}

	if (error)
	{
		entry->counters.error.elevel = error->elevel;
		strlcpy(entry->counters.error.sqlcode, error->sqlcode, SQLCODE_LEN);
		strlcpy(entry->counters.error.message, error->message, ERROR_MESSAGE_LEN);
	}

	if (pgsm_extract_comments && stats->comments &&
		!entry->counters.info.comments[0])
		strlcpy(entry->counters.info.comments, stats->comments, COMMENTS_LEN);

	if (stats->appname[0] != '\0' && !entry->counters.info.application_name[0])
		strlcpy(entry->counters.info.application_name, stats->appname, NAMEDATALEN);

	entry->counters.info.num_relations = num_relations;
	for (int i = 0; i < num_relations; i++)
		strlcpy(entry->counters.info.relations[i], relations[i], REL_LEN);

	if (DsaPointerIsValid(parent_query_pointer) &&
		!DsaPointerIsValid(entry->counters.info.parent_query))
	{
		entry->counters.info.parent_query = parent_query_pointer;
		parent_query_pointer = InvalidDsaPointer;
	}

	Assert(key.parentid != INT64CONST(0) ||
		   !DsaPointerIsValid(entry->counters.info.parent_query));

	SpinLockRelease(&entry->counters_lock);

	if (DsaPointerIsValid(parent_query_pointer))
		dsa_free(query_dsa_area, parent_query_pointer);

	pgsm_lock_release(pgsm);
}

/*
 * Reset all statement statistics.
 */
Datum
pg_stat_monitor_reset(PG_FUNCTION_ARGS)
{
	pgsmSharedState *pgsm;

	/* Safety check... */
	if (!IsSystemInitialized())
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("pg_stat_monitor: must be loaded via shared_preload_libraries"));

	pgsm = pgsm_get_ss();
	pgsm_lock_aquire(pgsm, LW_EXCLUSIVE);
	hash_entry_dealloc(INVALID_BUCKET_ID);
	pgsm_lock_release(pgsm);
	PG_RETURN_VOID();
}

Datum
pg_stat_monitor_1_0(PG_FUNCTION_ARGS)
{
	pg_stat_monitor_internal(fcinfo, PGSM_V1_0, true);
	return (Datum) 0;
}

Datum
pg_stat_monitor_2_0(PG_FUNCTION_ARGS)
{
	pg_stat_monitor_internal(fcinfo, PGSM_V2_0, true);
	return (Datum) 0;
}

Datum
pg_stat_monitor_2_1(PG_FUNCTION_ARGS)
{
	pg_stat_monitor_internal(fcinfo, PGSM_V2_1, true);
	return (Datum) 0;
}

Datum
pg_stat_monitor_2_3(PG_FUNCTION_ARGS)
{
	pg_stat_monitor_internal(fcinfo, PGSM_V2_3, true);
	return (Datum) 0;
}

Datum
pg_stat_monitor_2_4(PG_FUNCTION_ARGS)
{
	pg_stat_monitor_internal(fcinfo, PGSM_V2_4, true);
	return (Datum) 0;
}

/*
  * Legacy entry point for pg_stat_monitor() API versions 1.0
  */
Datum
pg_stat_monitor(PG_FUNCTION_ARGS)
{
	pg_stat_monitor_internal(fcinfo, PGSM_V1_0, true);
	return (Datum) 0;
}

static bool
IsBucketValid(uint64 bucketid, TimestampTz now)
{
	long		secs;
	int			microsecs;
	pgsmSharedState *pgsm = pgsm_get_ss();

	TimestampDifference(pgsm->bucket_start_time[bucketid], now, &secs, &microsecs);

	return secs <= (int64) pgsm_bucket_time * pgsm_max_buckets;
}

/* Common code for all versions of pg_stat_monitor() */
static void
pg_stat_monitor_internal(FunctionCallInfo fcinfo,
						 pgsmVersion api_version,
						 bool showtext)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	bool		is_allowed_role;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;
	HASH_SEQ_STATUS hstat;
	TimestampTz now;
	uint64		current_bucket;
	pgsmEntry  *entry;
	pgsmSharedState *pgsm;
	int			expected_columns;

	is_allowed_role = has_privs_of_role(GetUserId(), ROLE_PG_READ_ALL_STATS);

	switch (api_version)
	{
		case PGSM_V1_0:
			expected_columns = PG_STAT_MONITOR_COLS_V1_0;
			break;
		case PGSM_V2_0:
			expected_columns = PG_STAT_MONITOR_COLS_V2_0;
			break;
		case PGSM_V2_1:
			expected_columns = PG_STAT_MONITOR_COLS_V2_1;
			break;
		case PGSM_V2_3:
			expected_columns = PG_STAT_MONITOR_COLS_V2_3;
			break;
		case PGSM_V2_4:
			expected_columns = PG_STAT_MONITOR_COLS_V2_4;
			break;
		default:
			Assert(false);
	}

	/* Disallow old api usage */
	if (api_version < PGSM_V2_0)
		ereport(ERROR,
				errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				errmsg("[pg_stat_monitor] pg_stat_monitor_internal: API version not supported."),
				errhint("Upgrade pg_stat_monitor extension"));
	/* Safety check... */
	if (!IsSystemInitialized())
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("[pg_stat_monitor] pg_stat_monitor_internal: Must be loaded via shared_preload_libraries."));

	/* Out of memory? */
	if (IsSystemOOM())
		ereport(WARNING,
				errcode(ERRCODE_OUT_OF_MEMORY),
				errmsg("[pg_stat_monitor] pg_stat_monitor_internal: Hash table is out of memory and can no longer store queries!"),
				errdetail("You may reset the view or when the buckets are deallocated, pg_stat_monitor will resume saving "
						  "queries. Alternatively, try increasing the value of pg_stat_monitor.pgsm_max."));

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				errmsg("[pg_stat_monitor] pg_stat_monitor_internal: Set-valued function called in context that cannot accept a set."));
	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				errmsg("[pg_stat_monitor] pg_stat_monitor_internal: Materialize mode required, but it is not "
					   "allowed in this context."));

	/* Switch into long-lived context to construct returned data structures */
	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	/* Build a tuple descriptor for our result type */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "[pg_stat_monitor] pg_stat_monitor_internal: Return type must be a row type.");

	if (tupdesc->natts != expected_columns)
		elog(ERROR, "[pg_stat_monitor] pg_stat_monitor_internal: Incorrect number of output arguments, received %d, required %d.", tupdesc->natts, expected_columns);

	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	MemoryContextSwitchTo(oldcontext);

	pgsm = pgsm_get_ss();
	pgsm_lock_aquire(pgsm, LW_SHARED);
	hash_seq_init(&hstat, get_pgsmHash());

	now = GetCurrentTimestamp();
	current_bucket = pg_atomic_read_u64(&pgsm->current_bucket_id);

	while ((entry = hash_seq_search(&hstat)) != NULL)
	{
		Datum		values[PG_STAT_MONITOR_COLS] = {0};
		bool		nulls[PG_STAT_MONITOR_COLS] = {0};
		int			i = 0;
		Counters	tmp;
		double		stddev;
		int64		queryid = entry->key.queryid;
		int64		bucketid = entry->key.bucket_id;
		Oid			dbid = entry->key.dbid;
		Oid			userid = entry->key.userid;
		uint32		ip = entry->key.ip;
		int64		planid = entry->key.planid;
		int64		parentid = entry->key.parentid;
		int64		pgsm_query_id = entry->pgsm_query_id;
		char	   *query_text;
		char	   *parent_query_text = NULL;
		bool		toplevel = entry->key.toplevel;
		bool		visible = is_allowed_role || userid == GetUserId();

		/* Load the query text from dsa area */
		if (DsaPointerIsValid(entry->query))
		{
			dsa_area   *query_dsa_area;

			query_dsa_area = get_dsa_area_for_query_text();
			query_text = dsa_get_address(query_dsa_area, entry->query);
		}
		else
			query_text = "Query string not available";	/* Should never happen */

		/* copy counters to a local variable to keep locking time short */
		SpinLockAcquire(&entry->counters_lock);
		tmp = entry->counters;
		SpinLockRelease(&entry->counters_lock);

		/*
		 * In case that query plan is enabled, there is no need to show 0
		 * planid query
		 */
		if (tmp.info.cmd_type == CMD_SELECT && pgsm_enable_query_plan && planid == 0)
			continue;

		if (!IsBucketValid(bucketid, now))
			continue;

		/* read the parent query text if any */
		if (parentid != INT64CONST(0))
		{
			if (DsaPointerIsValid(tmp.info.parent_query))
			{
				dsa_area   *query_dsa_area;

				query_dsa_area = get_dsa_area_for_query_text();
				parent_query_text = dsa_get_address(query_dsa_area, tmp.info.parent_query);
			}
			else
				parent_query_text = "parent query text not available";
		}

		/* bucketid at column number 0 */
		values[i++] = Int64GetDatumFast(bucketid);

		/* userid at column number 1 */
		values[i++] = ObjectIdGetDatum(userid);

		/* username at column number 2 */
		values[i++] = CStringGetTextDatum(entry->username);

		/* dbid at column number 3 */
		values[i++] = ObjectIdGetDatum(dbid);

		/* datname at column number 4 */
		values[i++] = CStringGetTextDatum(entry->datname);

		/* ip address at column number 5 */
		if (visible)
			values[i++] = UInt32GetDatum(ip);
		else
			nulls[i++] = true;

		/* queryid at column number 6 */
		if (visible)
			values[i++] = Int64GetDatum(queryid);
		else
			nulls[i++] = true;

		/* planid at column number 7 */
		if (visible && planid)
			values[i++] = Int64GetDatum(planid);
		else
			nulls[i++] = true;

		if (!showtext)
		{
			/* query and plan at column number 8 and 9, text not requested */
			nulls[i++] = true;
			nulls[i++] = true;
		}
		else if (visible)
		{
			/* query at column number 8 */
			values[i++] = CStringGetTextDatum(query_text);
			/* plan at column number 9 */
			if (planid && tmp.planinfo.plan_text[0])
				values[i++] = CStringGetTextDatum(tmp.planinfo.plan_text);
			else
				nulls[i++] = true;
		}
		else
		{
			/* query and plan at column number 8 and 9 */
			values[i++] = CStringGetTextDatum("<insufficient privilege>");
			values[i++] = CStringGetTextDatum("<insufficient privilege>");
		}

		/* pgsm_query_id at column number 10 */
		if (visible && pgsm_query_id)
			values[i++] = Int64GetDatum(pgsm_query_id);
		else
			nulls[i++] = true;

		/* parentid and top_query at column number 11 and 12 */
		if (!visible)
		{
			nulls[i++] = true;
			if (showtext)
				values[i++] = CStringGetTextDatum("<insufficient privilege>");
			else
				nulls[i++] = true;
		}
		else if (parentid != INT64CONST(0))
		{
			values[i++] = Int64GetDatum(parentid);
			if (showtext)
				values[i++] = CStringGetTextDatum(parent_query_text);
			else
				nulls[i++] = true;
		}
		else
		{
			nulls[i++] = true;
			nulls[i++] = true;
		}

		/* application_name at column number 13 */
		if (strlen(tmp.info.application_name) > 0)
			values[i++] = CStringGetTextDatum(tmp.info.application_name);
		else
			nulls[i++] = true;

		/* relations at column number 14 */
		if (tmp.info.num_relations > 0)
		{
			StringInfoData buf;

			initStringInfo(&buf);

			for (int j = 0; j < tmp.info.num_relations; j++)
			{
				if (j > 0)
					appendStringInfoChar(&buf, ',');
				appendStringInfoString(&buf, tmp.info.relations[j]);
			}

			values[i++] = CStringGetTextDatum(buf.data);
			pfree(buf.data);
		}
		else
			nulls[i++] = true;

		/* cmd_type at column number 15 */
		if (tmp.info.cmd_type == CMD_NOTHING)
			nulls[i++] = true;
		else
			values[i++] = Int64GetDatumFast((int64) tmp.info.cmd_type);

		/* elevel at column number 16 */
		values[i++] = Int64GetDatumFast(tmp.error.elevel);

		/* sqlcode at column number 17 */
		if (strlen(tmp.error.sqlcode) == 0)
			nulls[i++] = true;
		else
			values[i++] = CStringGetTextDatum(tmp.error.sqlcode);

		/* message at column number 18 */
		if (!visible)
			values[i++] = CStringGetTextDatum("<insufficient privilege>");
		else if (strlen(tmp.error.message) != 0)
			values[i++] = CStringGetTextDatum(tmp.error.message);
		else
			nulls[i++] = true;

		/* bucket_start_time at column number 19 */
		values[i++] = TimestampTzGetDatum(pgsm->bucket_start_time[entry->key.bucket_id]);

		if (tmp.calls.calls == 0)
		{
			/* Query of pg_stat_monitor itself started from zero count */
			tmp.calls.calls++;
			tmp.resp_calls[0]++;
		}

		/* calls at column number 20 */
		values[i++] = Int64GetDatumFast(tmp.calls.calls);

		/* total_time at column number 21 */
		values[i++] = Float8GetDatumFast(tmp.time.total_time);

		/* min_time at column number 22 */
		values[i++] = Float8GetDatumFast(tmp.time.min_time);

		/* max_time at column number 23 */
		values[i++] = Float8GetDatumFast(tmp.time.max_time);

		/* mean_time at column number 24 */
		values[i++] = Float8GetDatumFast(tmp.time.mean_time);
		if (tmp.calls.calls > 1)
			stddev = sqrt(tmp.time.sum_var_time / tmp.calls.calls);
		else
			stddev = 0.0;

		/* stddev_exec_time at column number 25 */
		values[i++] = Float8GetDatumFast(stddev);

		/* rows at column number 26 */
		values[i++] = Int64GetDatumFast(tmp.calls.rows);

		if (tmp.calls.calls == 0)
		{
			/* Query of pg_stat_monitor itslef started from zero count */
			tmp.calls.calls++;
			tmp.resp_calls[0]++;
		}

		/* plans at column number 27 */
		values[i++] = Int64GetDatumFast(tmp.plancalls.calls);

		/* total_plan_time at column number 28 */
		values[i++] = Float8GetDatumFast(tmp.plantime.total_time);

		/* min_plan_time at column number 29 */
		values[i++] = Float8GetDatumFast(tmp.plantime.min_time);

		/* max_plan_time at column number 30 */
		values[i++] = Float8GetDatumFast(tmp.plantime.max_time);

		/* mean_plan_time at column number 31 */
		values[i++] = Float8GetDatumFast(tmp.plantime.mean_time);
		if (tmp.plancalls.calls > 1)
			stddev = sqrt(tmp.plantime.sum_var_time / tmp.plancalls.calls);
		else
			stddev = 0.0;

		/* stddev_plan_time at column number 32 */
		values[i++] = Float8GetDatumFast(stddev);

		/* blocks are from column number 33 - 48 */
		values[i++] = Int64GetDatumFast(tmp.blocks.shared_blks_hit);
		values[i++] = Int64GetDatumFast(tmp.blocks.shared_blks_read);
		values[i++] = Int64GetDatumFast(tmp.blocks.shared_blks_dirtied);
		values[i++] = Int64GetDatumFast(tmp.blocks.shared_blks_written);
		values[i++] = Int64GetDatumFast(tmp.blocks.local_blks_hit);
		values[i++] = Int64GetDatumFast(tmp.blocks.local_blks_read);
		values[i++] = Int64GetDatumFast(tmp.blocks.local_blks_dirtied);
		values[i++] = Int64GetDatumFast(tmp.blocks.local_blks_written);
		values[i++] = Int64GetDatumFast(tmp.blocks.temp_blks_read);
		values[i++] = Int64GetDatumFast(tmp.blocks.temp_blks_written);
		values[i++] = Float8GetDatumFast(tmp.blocks.shared_blk_read_time);
		values[i++] = Float8GetDatumFast(tmp.blocks.shared_blk_write_time);
		if (api_version >= PGSM_V2_1)
		{
			values[i++] = Float8GetDatumFast(tmp.blocks.local_blk_read_time);
			values[i++] = Float8GetDatumFast(tmp.blocks.local_blk_write_time);
		}
		values[i++] = Float8GetDatumFast(tmp.blocks.temp_blk_read_time);
		values[i++] = Float8GetDatumFast(tmp.blocks.temp_blk_write_time);

		/* resp_calls at column number 49 */
		values[i++] = intarray_get_datum(tmp.resp_calls, hist_bucket_count_total);

		/* cpu_user_time at column number 50 */
		values[i++] = Float8GetDatumFast(tmp.sysinfo.utime);

		/* cpu_sys_time at column number 51 */
		values[i++] = Float8GetDatumFast(tmp.sysinfo.stime);

		/* wal_records at column number 52 */
		values[i++] = Int64GetDatumFast(tmp.walusage.wal_records);

		/* wal_fpi at column number 53 */
		values[i++] = Int64GetDatumFast(tmp.walusage.wal_fpi);

		{
			char		buf[256];
			Datum		wal_bytes;

			snprintf(buf, sizeof(buf), UINT64_FORMAT, tmp.walusage.wal_bytes);

			/* Convert to numeric */
			wal_bytes = DirectFunctionCall3(numeric_in,
											CStringGetDatum(buf),
											ObjectIdGetDatum(0),
											Int32GetDatum(-1));
			/* wal_bytes at column number 54 */
			values[i++] = wal_bytes;
		}

		if (api_version >= PGSM_V2_3)
		{
			/* wal_buffers_full at column number 55 */
			values[i++] = Int64GetDatumFast(tmp.walusage.wal_buffers_full);
		}

		/* comments at column number 56 */
		if (!showtext)
			nulls[i++] = true;
		else if (!visible)
			values[i++] = CStringGetTextDatum("<insufficient privilege>");
		else if (strlen(tmp.info.comments) != 0)
			values[i++] = CStringGetTextDatum(tmp.info.comments);
		else
			nulls[i++] = true;

		/* blocks are from column number 57 - 64 */
		values[i++] = Int64GetDatumFast(tmp.jitinfo.jit_functions);
		values[i++] = Float8GetDatumFast(tmp.jitinfo.jit_generation_time);
		values[i++] = Int64GetDatumFast(tmp.jitinfo.jit_inlining_count);
		values[i++] = Float8GetDatumFast(tmp.jitinfo.jit_inlining_time);
		values[i++] = Int64GetDatumFast(tmp.jitinfo.jit_optimization_count);
		values[i++] = Float8GetDatumFast(tmp.jitinfo.jit_optimization_time);
		values[i++] = Int64GetDatumFast(tmp.jitinfo.jit_emission_count);
		values[i++] = Float8GetDatumFast(tmp.jitinfo.jit_emission_time);
		if (api_version >= PGSM_V2_1)
		{
			/* at column number 65 */
			values[i++] = Int64GetDatumFast(tmp.jitinfo.jit_deform_count);
			values[i++] = Float8GetDatumFast(tmp.jitinfo.jit_deform_time);
		}

		if (api_version >= PGSM_V2_3)
		{
			/* at column number 67 */
			values[i++] = Int64GetDatumFast(tmp.parallel_workers_to_launch);
			values[i++] = Int64GetDatumFast(tmp.parallel_workers_launched);
		}

		if (api_version >= PGSM_V2_4)
		{
			/* at column number 69 */
			values[i++] = Int64GetDatumFast(tmp.generic_plan_calls);
			values[i++] = Int64GetDatumFast(tmp.custom_plan_calls);
		}

		if (api_version >= PGSM_V2_1)
		{
			/* at column number 71 */
			values[i++] = TimestampTzGetDatum(entry->stats_since);
			/* exists for compatibility with pg_stat_statements */
			values[i++] = TimestampTzGetDatum(entry->stats_since);
		}

		/* toplevel at column number 73 */
		values[i++] = BoolGetDatum(toplevel);

		/* bucket_done at column number 74 */
		values[i++] = BoolGetDatum(bucketid != current_bucket);

		/* clean up and return the tuplestore */
		tuplestore_putvalues(tupstore, tupdesc, values, nulls);
	}
	/* clean up and return the tuplestore */
	pgsm_lock_release(pgsm);
}

static const char *
decode_error_level(int elevel)
{
	switch (elevel)
	{
		case 0:					/* compatibility with legacy code */
			return "";
		case DEBUG5:
			return "DEBUG5";
		case DEBUG4:
			return "DEBUG4";
		case DEBUG3:
			return "DEBUG3";
		case DEBUG2:
			return "DEBUG2";
		case DEBUG1:
			return "DEBUG1";
		case LOG:
			return "LOG";
		case LOG_SERVER_ONLY:
			return "LOG_SERVER_ONLY";
		case INFO:
			return "INFO";
		case NOTICE:
			return "NOTICE";
		case WARNING:
			return "WARNING";
		case WARNING_CLIENT_ONLY:
			return "WARNING_CLIENT_ONLY";
		case ERROR:
			return "ERROR";
		case FATAL:
			return "FATAL";
#if PG_VERSION_NUM >= 190000
		case FATAL_CLIENT_ONLY:
			return "FATAL_CLIENT_ONLY";
#endif
		case PANIC:
			return "PANIC";
		default:
			return NULL;
	}
}

Datum
pg_stat_monitor_decode_error_level(PG_FUNCTION_ARGS)
{
	const char *severity = decode_error_level(PG_GETARG_INT32(0));

	if (severity == NULL)
		PG_RETURN_NULL();

	PG_RETURN_TEXT_P(cstring_to_text(severity));
}

static const char *
get_cmd_type(int cmd_type)
{
	switch (cmd_type)
	{
		case CMD_UNKNOWN:
			return "";			/* compatibility with legacy code */
		case CMD_SELECT:
			return "SELECT";
		case CMD_UPDATE:
			return "UPDATE";
		case CMD_INSERT:
			return "INSERT";
		case CMD_DELETE:
			return "DELETE";
#if PG_VERSION_NUM >= 150000
		case CMD_MERGE:
			return "MERGE";
#endif
		case CMD_UTILITY:
			return "UTILITY";
		case CMD_NOTHING:
			return "NOTHING";
		default:
			return NULL;
	}
}

Datum
pg_stat_monitor_get_cmd_type(PG_FUNCTION_ARGS)
{
	const char *cmd_string = get_cmd_type(PG_GETARG_INT32(0));

	if (cmd_string == NULL)
		PG_RETURN_NULL();

	PG_RETURN_TEXT_P(cstring_to_text(cmd_string));
}

static uint64
get_next_wbucket(pgsmSharedState *pgsm)
{
	struct timeval tv;
	uint64		new_bucket_id;
	time_t		new_bucket_start;

	gettimeofday(&tv, NULL);

	/*
	 * If current bucket expired we loop attempting to update
	 * current_bucket_start.
	 *
	 * pg_atomic_compare_exchange_u64 may fail in two possible ways: 1.
	 * Another thread/process updated the variable before us. 2. A spurious
	 * failure / hardware event.
	 *
	 * In both failure cases we read current_bucket_start from memory again,
	 * if it was a spurious failure then the value of current_bucket_start
	 * must be the same as before, which will cause the while loop to execute
	 * again.
	 *
	 * If another thread updated current_bucket_start, then its current value
	 * will definitely make the while condition to fail, we can stop the loop
	 * as another thread has already updated current_bucket_start.
	 */
	for (;;)
	{
		uint64		current_bucket_start = pg_atomic_read_u64(&pgsm->current_bucket_start);

		if ((uint64) tv.tv_sec < current_bucket_start + (uint64) pgsm_bucket_time)
			return pg_atomic_read_u64(&pgsm->current_bucket_id);

		if (pg_atomic_compare_exchange_u64(&pgsm->current_bucket_start, &current_bucket_start, (uint64) tv.tv_sec))
			break;
	}

	new_bucket_id = (tv.tv_sec / pgsm_bucket_time) % pgsm_max_buckets;

	pg_atomic_write_u64(&pgsm->current_bucket_id, new_bucket_id);

	/*
	 * There is a race condition here where entries might get lost if the
	 * bucket update/insert lock in pgsm_store() is taken before we grab this
	 * lock by another backend which also attempts to insert into the new
	 * bucket.
	 */
	pgsm_lock_aquire(pgsm, LW_EXCLUSIVE);
	hash_entry_dealloc(new_bucket_id);
	pgsm_lock_release(pgsm);

	new_bucket_start = tv.tv_sec - tv.tv_sec % pgsm_bucket_time;

	pg_atomic_write_u64(&pgsm->current_bucket_start, (uint64) new_bucket_start);

	pgsm->bucket_start_time[new_bucket_id] = (TimestampTz) (new_bucket_start -
															(POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * SECS_PER_DAY) * USECS_PER_SEC;

	return new_bucket_id;
}

/*
 * This function expects a NORMALIZED query as the input. It iterates over the
 * normalized query skipping comments and multiple spaces. All spaces are
 * converted to ' ' so that we the calculation is independent of the space
 * type whether newline, tab, or any other type. Trailing and leading spaces
 * are also removed before calculating the hash.
 */
static int64
get_pgsm_query_id_hash(const char *norm_query, int norm_len)
{
	char	   *query;
	char	   *q_iter;
	const char *norm_q_iter = norm_query;
	bool		space = false;
	int64		pgsm_query_id;

	Assert(norm_query != NULL);

	if (!pgsm_enable_pgsm_query_id)
		return 0;

	query = palloc(norm_len + 1);
	q_iter = query;

	while (*norm_q_iter && norm_q_iter < norm_query + norm_len)
	{
		if (*norm_q_iter == '/' && *(norm_q_iter + 1) == '*')
		{
			/* Skip multiline comments */
			norm_q_iter++;
			norm_q_iter++;

			while (*norm_q_iter)
			{
				if (*norm_q_iter == '*' && *(norm_q_iter + 1) == '/')
				{
					norm_q_iter++;
					norm_q_iter++;
					break;
				}

				norm_q_iter++;
			}
		}
		else if (*norm_q_iter == '-' && *(norm_q_iter + 1) == '-')
		{
			/* Skip single line comments */
			norm_q_iter++;
			norm_q_iter++;

			while (*norm_q_iter && *norm_q_iter != '\n')
				norm_q_iter++;
		}
		else if (scanner_isspace(*norm_q_iter))
		{
			/* Convert white spaces into single space */
			norm_q_iter++;

			space = true;
		}
		else
		{
			/* Output a single space unless at start of query */
			if (space && q_iter != query)
				*q_iter++ = ' ';

			space = false;

			*q_iter++ = *norm_q_iter++;
		}
	}

	*q_iter = '\0';

	pgsm_query_id = pgsm_hash_string(query, q_iter - query);

	pfree(query);

	return pgsm_query_id;
}

/*
 * Generate a normalized version of the query string that will be used to
 * represent all similar queries.
 *
 * Note that the normalized representation may well vary depending on
 * just which "equivalent" query is used to create the hashtable entry.
 * We assume this is OK.
 *
 * If query_loc > 0, then "query" has been advanced by that much compared to
 * the original string start, so we need to translate the provided locations
 * to compensate.  (This lets us avoid re-scanning statements before the one
 * of interest, so it's worth doing.)
 *
 * *query_len_p contains the input string length, and is updated with
 * the result string length on exit.  The resulting string might be longer
 * or shorter depending on what happens with replacement of constants.
 *
 * Returns a palloc'd string.
 */
static char *
generate_normalized_query(const JumbleState *jstate, const char *query,
						  int query_loc, int *query_len_p)
{
	StringInfoData norm_query;
	int			query_len = *query_len_p;
	int			len_to_wrt,		/* Length (in bytes) to write */
				quer_loc = 0,	/* Source query byte location */
				last_off = 0,	/* Offset from start for previous tok */
				last_tok_len = 0;	/* Length (in bytes) of that tok */
#if PG_VERSION_NUM >= 180000
	int			num_constants_replaced = 0;
#endif
	LocationLen *locs = NULL;

	/*
	 * Our output buffer is an expansible StringInfo, but avoid enlarging it
	 * in most cases by reserving extra space for each constant location.
	 */
	Assert(jstate->clocations_count > 0);
#if PG_VERSION_NUM >= 180000
	initStringInfoExt(&norm_query, query_len + jstate->clocations_count * 10);
#else
	initStringInfo(&norm_query);
#endif

	/*
	 * Determine constants' lengths (core system only gives us locations), and
	 * return a sorted copy of jstate's LocationLen data with lengths filled
	 * in.
	 */
	locs = ComputeConstantLengths(jstate, query, query_loc);

	for (int i = 0; i < jstate->clocations_count; i++)
	{
		int			off,		/* Offset from start for cur tok */
					tok_len;	/* Length (in bytes) of that tok */

#if PG_VERSION_NUM >= 180000

		/*
		 * If we have an external param at this location, but no lists are
		 * being squashed across the query, then we skip here; this will make
		 * us print the characters found in the original query that represent
		 * the parameter in the next iteration (or after the loop is done),
		 * which is a bit odd but seems to work okay in most cases.
		 */
		if (locs[i].extern_param && !jstate->has_squashed_lists)
			continue;
#endif

		off = locs[i].location;

		/* Adjust recorded location if we're dealing with partial string */
		off -= query_loc;

		tok_len = locs[i].length;

		if (tok_len < 0)
			continue;			/* ignore any duplicates */

		/* Copy next chunk (what precedes the next constant) */
		len_to_wrt = off - last_off;
		len_to_wrt -= last_tok_len;
		Assert(len_to_wrt >= 0);
		appendBinaryStringInfo(&norm_query, query + quer_loc, len_to_wrt);

#if PG_VERSION_NUM >= 180000

		/*
		 * And insert a param symbol in place of the constant token; and, if
		 * we have a squashable list, insert a placeholder comment starting
		 * from the list's second value.
		 */
		appendStringInfo(&norm_query, "$%d%s",
						 num_constants_replaced + 1 + jstate->highest_extern_param_id,
						 locs[i].squashed ? " /*, ... */" : "");
		num_constants_replaced++;
#else
		/* And insert a param symbol in place of the constant token */
		appendStringInfo(&norm_query, "$%d",
						 i + 1 + jstate->highest_extern_param_id);
#endif

		/* move forward */
		quer_loc = off + tok_len;
		last_off = off;
		last_tok_len = tok_len;
	}

	/* Clean up, if needed */
	if (locs)
		pfree(locs);

	/*
	 * We've copied up until the last ignorable constant.  Copy over the
	 * remaining bytes of the original query string.
	 */
	len_to_wrt = query_len - quer_loc;

	Assert(len_to_wrt >= 0);
	appendBinaryStringInfo(&norm_query, query + quer_loc, len_to_wrt);

	*query_len_p = norm_query.len;
	return norm_query.data;
}

#if PG_VERSION_NUM < 190000

/*
 * Compatibility version of ComputeConstantLengths for Postgres < 19.
 *
 * Given a valid SQL string and an array of constant-location records,
 * fill in the textual lengths of those constants.
 *
 * The constants may use any allowed constant syntax, such as float literals,
 * bit-strings, single-quoted strings and dollar-quoted strings.  This is
 * accomplished by using the public API for the core scanner.
 *
 * It is the caller's job to ensure that the string is a valid SQL statement
 * with constants at the indicated locations.  Since in practice the string
 * has already been parsed, and the locations that the caller provides will
 * have originated from within the authoritative parser, this should not be
 * a problem.
 *
 * Duplicate constant pointers are possible, and will have their lengths
 * marked as '-1', so that they are later ignored.  (Actually, we assume the
 * lengths were initialized as -1 to start with, and don't change them here.)
 *
 * If query_loc > 0, then "query" has been advanced by that much compared to
 * the original string start, so we need to translate the provided locations
 * to compensate.  (This lets us avoid re-scanning statements before the one
 * of interest, so it's worth doing.)
 *
 * N.B. There is an assumption that a '-' character at a Const location begins
 * a negative numeric constant.  This precludes there ever being another
 * reason for a constant to start with a '-'.
 *
 * Returns a sorted copy of jstate's LocationLen data with lengths filled in.
 * The caller is responsible for pfree'ing the result.
 */
static LocationLen *
ComputeConstantLengths(const JumbleState *jstate, const char *query,
					   int query_loc)
{
	LocationLen *locs;
	core_yyscan_t yyscanner;
	core_yy_extra_type yyextra;
	core_YYSTYPE yylval;
	YYLTYPE		yylloc;
#if PG_VERSION_NUM < 180000
	int			last_loc = -1;
#endif

	if (jstate->clocations_count == 0)
		return NULL;

	/* Copy constant locations to avoid modifying jstate */
	locs = palloc(sizeof(LocationLen) * jstate->clocations_count);
	memcpy(locs, jstate->clocations,
		   jstate->clocations_count * sizeof(LocationLen));

	/*
	 * Sort the records by location so that we can process them in order while
	 * scanning the query text.
	 */
	if (jstate->clocations_count > 1)
		qsort(locs, jstate->clocations_count,
			  sizeof(LocationLen), comp_location);

	/* initialize the flex scanner --- should match raw_parser() */
	yyscanner = scanner_init(query,
							 &yyextra,
							 &ScanKeywords,
							 ScanKeywordTokens);

	/* we don't want to re-emit any escape string warnings */
	yyextra.escape_string_warning = false;

	/* Search for each constant, in sequence */
	for (int i = 0; i < jstate->clocations_count; i++)
	{
		int			loc = locs[i].location;
		int			tok;

		/* Adjust recorded location if we're dealing with partial string */
		loc -= query_loc;

		Assert(loc >= 0);

#if PG_VERSION_NUM >= 180000

		/* Ignore constants after the first one in the same location */
		if (i > 0 && locs[i].location == locs[i - 1].location)
		{
			locs[i].length = -1;
			continue;
		}

		if (locs[i].squashed)
			continue;			/* squashable list, ignore */
#else
		if (loc <= last_loc)
			continue;			/* Duplicate constant, ignore */
#endif

		/* Lex tokens until we find the desired constant */
		for (;;)
		{
			tok = core_yylex(&yylval, &yylloc, yyscanner);

			/* We should not hit end-of-string, but if we do, behave sanely */
			if (tok == 0)
				break;			/* out of inner for-loop */

			/*
			 * We should find the token position exactly, but if we somehow
			 * run past it, work with that.
			 */
			if (yylloc >= loc)
			{
				if (query[loc] == '-')
				{
					/*
					 * It's a negative value - this is the one and only case
					 * where we replace more than a single token.
					 *
					 * Do not compensate for the core system's special-case
					 * adjustment of location to that of the leading '-'
					 * operator in the event of a negative constant.  It is
					 * also useful for our purposes to start from the minus
					 * symbol.  In this way, queries like "select * from foo
					 * where bar = 1" and "select * from foo where bar = -2"
					 * will have identical normalized query strings.
					 */
					tok = core_yylex(&yylval, &yylloc, yyscanner);
					if (tok == 0)
						break;	/* out of inner for-loop */
				}

				/*
				 * We now rely on the assumption that flex has placed a zero
				 * byte after the text of the current token in scanbuf.
				 */
				locs[i].length = strlen(yyextra.scanbuf + loc);
				break;			/* out of inner for-loop */
			}
		}

		/* If we hit end-of-string, give up, leaving remaining lengths -1 */
		if (tok == 0)
			break;

#if PG_VERSION_NUM < 180000
		last_loc = loc;
#endif
	}

	scanner_finish(yyscanner);

	return locs;
}

/*
 * comp_location: comparator for qsorting LocationLen structs by location
 */
static int
comp_location(const void *a, const void *b)
{
	int			l = ((const LocationLen *) a)->location;
	int			r = ((const LocationLen *) b)->location;

	if (l < r)
		return -1;
	else if (l > r)
		return +1;
	else
		return 0;
}

#endif							/* PG_VERSION_NUM < 190000 */

/* Convert array of integers into Text datum */
static Datum
intarray_get_datum(const int32 *arr, int len)
{
	StringInfoData str;
	Datum		datum;

	if (len < 1)
		return CStringGetTextDatum("");

	initStringInfo(&str);
	appendStringInfo(&str, "%d", arr[0]);

	for (int i = 1; i < len; i++)
		appendStringInfo(&str, ",%d", arr[i]);

	datum = CStringGetTextDatum(str.data);
	pfree(str.data);

	return datum;
}

Datum
pg_stat_monitor_hook_stats(PG_FUNCTION_ARGS)
{
	return (Datum) 0;
}

static void
pgsm_emit_log_hook(ErrorData *edata)
{
	if (!IsSystemInitialized() || edata == NULL)
		goto exit;

	if (IsParallelWorker())
		goto exit;

	/* Check if PostgreSQL has finished its own bootstrapping code. */
	if (MyProc == NULL)
		goto exit;

	if (edata->elevel >= WARNING && debug_query_string && !disable_error_capture && !IsSystemOOM())
		pgsm_store_error(debug_query_string, edata);

	/* We need to make sure we re-enable error capture if query was aborted */
	if (edata->elevel >= ERROR)
		disable_error_capture = false;
exit:
	if (prev_emit_log_hook)
		prev_emit_log_hook(edata);
}

static bool
IsSystemInitialized(void)
{
	return system_init;
}

/*
 * Calculate the time difference in milliseconds.
 */
static double
time_diff(struct timeval end, struct timeval start)
{
	return (end.tv_sec - start.tv_sec) * 1000.0 + (end.tv_usec - start.tv_usec) / 1000.0;
}

/* Validate histogram values and find the max number of histogram buckets that can be created */
static void
set_histogram_bucket_timings(void)
{
	hist_bucket_min = pgsm_histogram_min;
	hist_bucket_max = pgsm_histogram_max;
	hist_bucket_count_user = pgsm_histogram_buckets;

	if (hist_bucket_count_user >= 2)
	{
		int			b_count = hist_bucket_count_user;

		for (; hist_bucket_count_user > 0; hist_bucket_count_user--)
		{
			/* TODO: This is likely broken as it ignores pgsm_histogram_min */
			double		b2_start = histogram_bucket_boundary(1);
			double		b2_end = histogram_bucket_boundary(2);

			/*
			 * The first bucket size will always be one or greater as we're
			 * doing min value + e^0; and e^0 = 1. Checking if histograms
			 * buckets overlap. That can only happen if the second bucket size
			 * is zero as we using exponential bucket sizes. Therefore, if the
			 * second bucket size is greater than 1, we'll never have
			 * overlapping buckets.
			 */
			if (b2_start != b2_end)
			{
				break;
			}
		}

		if (b_count != hist_bucket_count_user)
			ereport(WARNING,
					errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("pg_stat_monitor: Histogram buckets are overlapping."),
					errdetail("Histogram bucket size is set to %d [not including outlier buckets].", hist_bucket_count_user));
	}

	/*
	 * Important that we keep user bucket count separate for calculations, but
	 * must add 1 for max outlier queries. However, for min, bucket should
	 * only be added if the minimum value provided by user is greater than 0
	 */
	hist_bucket_count_total = hist_bucket_count_user + (int) (hist_bucket_max < HISTOGRAM_MAX_TIME) + (int) (hist_bucket_min > 0);

	for (int index = 0; index < hist_bucket_count_total; index++)
		hist_bucket_timings[index] = histogram_bucket_boundary(index);
}

/*
 * Given an index, return the upper histogram bucket boundary
 */
static double
histogram_bucket_boundary(int index)
{
	double		q_min = hist_bucket_min;
	double		q_max = hist_bucket_max;
	int			b_count = hist_bucket_count_total;
	int			b_count_user = hist_bucket_count_user;
	double		bucket_size;

	if (index == b_count - 1)
		return INFINITY;

	/*
	 * Can't do exp(0) as that returns 1. So handling the case of first entry
	 * specifically
	 */
	if (q_min > 0 && index == 0)
		return q_min;

	/*
	 * Equisized logarithmic values will yield exponential values as required.
	 * For calculating logarithmic value, we MUST use the number of bucket
	 * provided by the user.
	 */
	bucket_size = log(q_max - q_min) / (double) b_count_user;

	return q_min + exp(bucket_size * (index + (q_min == 0)));
}

/*
 * Get the histogram bucket index for a given query time.
 */
static int
get_histogram_bucket(double q_time)
{
	for (int index = 0; index < hist_bucket_count_total - 1; index++)
	{
		if (q_time <= hist_bucket_timings[index])
			return index;
	}

	return hist_bucket_count_total - 1;
}

/*
 * Get the timings of the histogram as a single string. The last bucket
 * has ellipses as the end value indication infinity.
 */
Datum
get_histogram_timings(PG_FUNCTION_ARGS)
{
	StringInfoData buf;

	initStringInfo(&buf);

	appendStringInfoChar(&buf, '{');

	for (int index = 0; index < hist_bucket_count_total; index++)
	{
		double		b_start = index > 0 ? hist_bucket_timings[index - 1] : 0;
		double		b_end = hist_bucket_timings[index];

		if (index == 0)
			appendStringInfoChar(&buf, '{');
		else
			appendStringInfoString(&buf, ", (");

		appendStringInfo(&buf, "%.3f - ", b_start);

		if (b_end == INFINITY)
			appendStringInfoString(&buf, "...");
		else
			appendStringInfo(&buf, "%.3f", b_end);

		appendStringInfoChar(&buf, '}');
	}

	appendStringInfoChar(&buf, '}');

	return CStringGetTextDatum(buf.data);
}

static bool
append_comment_char(char *comments, size_t buf_len, size_t *idx, char c)
{
	if (*idx >= buf_len - 1)
		return false;

	comments[(*idx)++] = c;

	return true;
}

static void
extract_query_comments(const char *query, int query_len, char *comments, size_t buf_len)
{
	const char *end = query + query_len;
	size_t		curr_len = 0;

	Assert(query != NULL);

	for (const char *q_iter = query; q_iter < end;)
	{
		if (*q_iter == '/' && q_iter + 1 < end && *(q_iter + 1) == '*')
		{
			/* Add separator between comments */
			if (curr_len > 0)
			{
				if (!append_comment_char(comments, buf_len, &curr_len, ','))
					goto terminate;
				if (!append_comment_char(comments, buf_len, &curr_len, ' '))
					goto terminate;
			}

			if (!append_comment_char(comments, buf_len, &curr_len, *(q_iter++)))
				goto terminate;
			if (!append_comment_char(comments, buf_len, &curr_len, *(q_iter++)))
				goto terminate;

			while (q_iter < end)
			{
				if (*q_iter == '*' && q_iter + 1 < end && *(q_iter + 1) == '/')
				{
					if (!append_comment_char(comments, buf_len, &curr_len, *(q_iter++)))
						goto terminate;
					if (!append_comment_char(comments, buf_len, &curr_len, *(q_iter++)))
						goto terminate;
					break;
				}

				if (!append_comment_char(comments, buf_len, &curr_len, *(q_iter++)))
					goto terminate;
			}
		}
		else
		{
			q_iter++;
		}
	}

terminate:
	comments[curr_len] = '\0';
}

static void
pgsm_lock_aquire(pgsmSharedState *pgsm, LWLockMode mode)
{
	/* Disable error capturing while holding the lock to avoid deadlocks */
	LWLockAcquire(pgsm->lock, mode);
	disable_error_capture = true;
}

static void
pgsm_lock_release(pgsmSharedState *pgsm)
{
	disable_error_capture = false;
	LWLockRelease(pgsm->lock);
}
