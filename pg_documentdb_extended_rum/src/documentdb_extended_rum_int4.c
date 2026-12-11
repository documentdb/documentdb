/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * Scalar integer operator-class support for extended RUM.
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/stratnum.h"
#include "fmgr.h"

#include "pg_documentdb_rum.h"

PG_FUNCTION_INFO_V1(documentdb_extended_rum_int4_extract_value);
PG_FUNCTION_INFO_V1(documentdb_extended_rum_int4_extract_query);
PG_FUNCTION_INFO_V1(documentdb_extended_rum_int4_consistent);
PG_FUNCTION_INFO_V1(documentdb_extended_rum_int4_compare_partial);


PGDLLEXPORT Datum
documentdb_extended_rum_int4_extract_value(PG_FUNCTION_ARGS)
{
	int32 *nentries = (int32 *) PG_GETARG_POINTER(1);
	Datum *entries = palloc(sizeof(Datum));

	*nentries = 1;
	entries[0] = PG_GETARG_DATUM(0);
	PG_RETURN_POINTER(entries);
}


PGDLLEXPORT Datum
documentdb_extended_rum_int4_extract_query(PG_FUNCTION_ARGS)
{
	int32 query = PG_GETARG_INT32(0);
	int32 *nentries = (int32 *) PG_GETARG_POINTER(1);
	StrategyNumber strategy = PG_GETARG_UINT16(2);
	bool **partialMatch = (bool **) PG_GETARG_POINTER(3);
	Pointer **extraData = (Pointer **) PG_GETARG_POINTER(4);
	Datum *entries = palloc(sizeof(Datum));

	*nentries = 1;
	*partialMatch = palloc(sizeof(bool));
	(*partialMatch)[0] = strategy != BTEqualStrategyNumber;

	switch (strategy)
	{
		case BTLessStrategyNumber:
		case BTLessEqualStrategyNumber:
		{
			int32 *originalQuery = palloc(sizeof(int32));

			/* Less-than scans start at PG_INT32_MIN; extraData keeps the upper bound. */
			*originalQuery = query;
			*extraData = palloc(sizeof(Pointer));
			(*extraData)[0] = (Pointer) originalQuery;
			entries[0] = Int32GetDatum(PG_INT32_MIN);
			break;
		}

		case BTEqualStrategyNumber:
		case BTGreaterEqualStrategyNumber:
		case BTGreaterStrategyNumber:
		{
			entries[0] = Int32GetDatum(query);
			break;
		}

		default:
		{
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("unsupported integer index strategy: %u", strategy)));
		}
	}

	PG_RETURN_POINTER(entries);
}


PGDLLEXPORT Datum
documentdb_extended_rum_int4_consistent(PG_FUNCTION_ARGS)
{
	bool *check = (bool *) PG_GETARG_POINTER(0);
	bool *recheck = (bool *) PG_GETARG_POINTER(5);

	*recheck = false;
	PG_RETURN_BOOL(check[0]);
}


PGDLLEXPORT Datum
documentdb_extended_rum_int4_compare_partial(PG_FUNCTION_ARGS)
{
	int32 indexedValue = PG_GETARG_INT32(1);
	StrategyNumber strategy = PG_GETARG_UINT16(2);
	int32 query = PG_GETARG_INT32(0);
	int comparison;

	if (strategy == BTLessStrategyNumber || strategy == BTLessEqualStrategyNumber)
	{
		query = *((int32 *) PG_GETARG_POINTER(3));
	}

	comparison = (indexedValue > query) - (indexedValue < query);

	/* Zero accepts a key, negative skips it, and positive ends the key scan. */
	switch (strategy)
	{
		case BTLessStrategyNumber:
		{
			PG_RETURN_INT32(comparison < 0 ? 0 : 1);
		}

		case BTLessEqualStrategyNumber:
		{
			PG_RETURN_INT32(comparison <= 0 ? 0 : 1);
		}

		case BTEqualStrategyNumber:
		{
			PG_RETURN_INT32(comparison);
		}

		case BTGreaterEqualStrategyNumber:
		{
			PG_RETURN_INT32(comparison >= 0 ? 0 : -1);
		}

		case BTGreaterStrategyNumber:
		{
			PG_RETURN_INT32(comparison > 0 ? 0 : -1);
		}

		default:
		{
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("unsupported integer index strategy: %u", strategy)));
		}
	}

	pg_unreachable();
}
