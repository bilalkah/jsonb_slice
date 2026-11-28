/*
 * Fetch byte ranges from one external, uncompressed JSONB value.
 */
#include "postgres.h"

#include <limits.h>

#include "access/detoast.h"
#include "access/heaptoast.h"
#include "utils/guc.h"

#include "jsonb_slice_core.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#if PG_VERSION_NUM >= 180000 && PG_VERSION_NUM < 200000
#define SLICE_HAVE_DIRECT_SCAN
#include "access/genam.h"
#include "access/nbtree.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/toast_internals.h"
#include "catalog/index.h"
#include "catalog/pg_am_d.h"
#include "utils/fmgroids.h"
#include "utils/rel.h"
#endif

enum
{
	SLICE_FETCH_AUTO,
	SLICE_FETCH_PORTABLE
};

static int fetch_path;
static const struct config_enum_entry fetch_paths[] = {
	{"auto", SLICE_FETCH_AUTO, false},
	{"portable", SLICE_FETCH_PORTABLE, false},
	{NULL, 0, false},
};

void
slice_toast_init(void)
{
	DefineCustomEnumVariable("jsonb_slice.fetch_path",
							 "Selects the fetch path for external JSONB.",
							 NULL, &fetch_path, SLICE_FETCH_AUTO, fetch_paths,
							 PGC_USERSET, 0, NULL, NULL, NULL);
}

bool
slice_source_init(struct varlena *attr, SliceSource *source)
{
	struct varatt_external pointer;

	if (!VARATT_IS_EXTERNAL_ONDISK(attr))
		return false;
	VARATT_EXTERNAL_GET_POINTER(pointer, attr);
	if (VARATT_EXTERNAL_IS_COMPRESSED(pointer))
		return false;

	source->attr = attr;
	source->total_size = VARATT_EXTERNAL_GET_EXTSIZE(pointer);
#ifdef SLICE_HAVE_DIRECT_SCAN
	if (fetch_path == SLICE_FETCH_AUTO)
	{
		source->toastrelid = pointer.va_toastrelid;
		source->valueid = pointer.va_valueid;
	}
#endif

	return source->total_size >= (int32)sizeof(uint32);
}

#ifdef SLICE_HAVE_DIRECT_SCAN
/* Bound index look-ahead so a small read does not collect a whole leaf page. */
#define SLICE_SCAN_AHEAD 4

typedef struct SliceToastScan
{
	Relation relation;
	Relation *indexes;
	int index_count;
	IndexScanDesc scan;
	TupleTableSlot *slot;
	int32 last;
	int32 current;
	const char *chunk_data;
	int32 chunk_size;
} SliceToastScan;

static bool
slice_scan_open(SliceSource *source)
{
	Relation relation = table_open(source->toastrelid, AccessShareLock);
	SliceToastScan *state;
	Relation index;
	int valid;

	if (relation->rd_rel->relam != HEAP_TABLE_AM_OID)
	{
		table_close(relation, AccessShareLock);
		source->toastrelid = InvalidOid;
		return false;
	}

	state = palloc(sizeof(*state));
	state->relation = relation;
	valid = toast_open_indexes(relation, AccessShareLock, &state->indexes,
							   &state->index_count);
	index = state->indexes[valid];
	if (ReindexIsProcessingIndex(RelationGetRelid(index)))
		ereport(
			ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("cannot access index \"%s\" while it is being reindexed",
					RelationGetRelationName(index))));

	state->slot = table_slot_create(relation, NULL);
#if PG_VERSION_NUM >= 190000
	state->scan = index_beginscan(relation, index, get_toast_snapshot(), NULL,
								  3, 0, SO_NONE);
#else
	state->scan =
		index_beginscan(relation, index, get_toast_snapshot(), NULL, 3, 0);
#endif
	state->current = -1;
	state->last = -1;
	source->scan = state;
	return true;
}

static void
slice_scan_position(SliceSource *source, int32 first, int32 last)
{
	SliceToastScan *state = source->scan;
	ScanKeyData keys[3];
	int32 final_chunk = (source->total_size - 1) / TOAST_MAX_CHUNK_SIZE;

	if (first >= state->current && last <= state->last)
		return;

	state->last = Min(last + SLICE_SCAN_AHEAD, final_chunk);
	state->current = first - 1;
	ScanKeyInit(&keys[0], 1, BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(source->valueid));
	ScanKeyInit(&keys[1], 2, BTGreaterEqualStrategyNumber, F_INT4GE,
				Int32GetDatum(first));
	ScanKeyInit(&keys[2], 2, BTLessEqualStrategyNumber, F_INT4LE,
				Int32GetDatum(state->last));
	index_rescan(state->scan, keys, lengthof(keys), NULL, 0);
}

/* Match the heap TOAST reader's chunk sequence and length checks. */
static void
slice_scan_next(SliceSource *source)
{
	SliceToastScan *state = source->scan;
	struct varlena *chunk;
	Datum datum;
	bool is_null;
	int32 expected = state->current + 1;
	int32 expected_size =
		Min(TOAST_MAX_CHUNK_SIZE,
			source->total_size - expected * TOAST_MAX_CHUNK_SIZE);

	if (!index_getnext_slot(state->scan, ForwardScanDirection, state->slot))
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal("missing chunk number %d for toast value %u",
								 expected, source->valueid)));
	datum = slot_getattr(state->slot, 2, &is_null);
	if (is_null || DatumGetInt32(datum) != expected)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal(
					 "invalid chunk sequence for toast value %u (expected %d)",
					 source->valueid, expected)));
	datum = slot_getattr(state->slot, 3, &is_null);
	chunk = (struct varlena *)DatumGetPointer(datum);
	if (is_null || VARATT_IS_EXTERNAL(chunk) || VARATT_IS_COMPRESSED(chunk) ||
		VARSIZE_ANY_EXHDR(chunk) != (Size)expected_size)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg_internal(
					 "invalid chunk data at chunk %d for toast value %u",
					 expected, source->valueid)));

	state->current = expected;
	state->chunk_data = VARDATA_ANY(chunk);
	state->chunk_size = expected_size;
}

static struct varlena *
slice_scan_fetch(SliceSource *source, int32 start, int32 size)
{
	SliceToastScan *state = source->scan;
	int32 first = start / TOAST_MAX_CHUNK_SIZE;
	int32 last = (start + size - 1) / TOAST_MAX_CHUNK_SIZE;
	int32 offset = start % TOAST_MAX_CHUNK_SIZE;
	struct varlena *result = palloc(VARHDRSZ + size);
	char *dest = VARDATA(result);
	int32 remaining = size;

	SET_VARSIZE(result, VARHDRSZ + size);
	slice_scan_position(source, first, last);
	for (int32 number = first; number <= last; number++)
	{
		int32 length;

		/* Adjacent ranges can start in the chunk still pinned in the slot. */
		while (state->current < number)
			slice_scan_next(source);
		length = Min(remaining, state->chunk_size - offset);
		memcpy(dest, state->chunk_data + offset, length);
		dest += length;
		remaining -= length;
		offset = 0;
	}
	return result;
}
#endif

void
slice_source_close(SliceSource *source)
{
#ifdef SLICE_HAVE_DIRECT_SCAN
	SliceToastScan *state = source->scan;

	if (state == NULL)
		return;
	ExecDropSingleTupleTableSlot(state->slot);
	index_endscan(state->scan);
	toast_close_indexes(state->indexes, state->index_count, AccessShareLock);
	table_close(state->relation, AccessShareLock);
	pfree(state);
	source->scan = NULL;
#endif
}

/* A successful read returns bytes owned by the caller, even on the scan path. */
struct varlena *
slice_source_fetch(SliceSource *source, int64 start, int64 size)
{
	struct varlena *result;

	if (start < 0 || size < 0 || start > source->total_size ||
		size > source->total_size - start || size > INT_MAX)
		return NULL;

#ifdef SLICE_HAVE_DIRECT_SCAN
	if (size > 0 && (source->scan != NULL || (OidIsValid(source->toastrelid) &&
											  slice_scan_open(source))))
		result = slice_scan_fetch(source, (int32)start, (int32)size);
	else
#endif
		result = detoast_attr_slice(source->attr, (int32)start, (int32)size);

	if (VARSIZE_ANY_EXHDR(result) != (Size)size)
	{
		pfree(result);
		return NULL;
	}
	source->fetched_bytes += size;
	return result;
}
