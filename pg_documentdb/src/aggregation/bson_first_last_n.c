/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * Unsorted first-N and last-N accumulators.
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <fmgr.h>
#include <funcapi.h>
#include <miscadmin.h>
#include <utils/memutils.h>

#include "commands/commands_common.h"
#include "io/bson_core.h"
#include "operators/bson_expression.h"
#include "operators/bson_expression_operators.h"
#include "utils/documentdb_errors.h"

#define FIRST_LAST_N_INITIAL_CAPACITY INT64CONST(16)

typedef struct BsonFirstLastNParameters
{
	int64 limit;
	pgbson *inputExpression;
	pgbson *variableSpec;
	char *collation;
} BsonFirstLastNParameters;

/*
 * Retains count documents, including NULL slots, in a capacity-sized ring.
 * head is the array index of the oldest retained document. Read from head
 * forward, wrapping to slot zero at the end of the array:
 * documents[(head + index) % capacity], for index from 0 to count - 1.
 */
typedef struct BsonFirstLastNRingBuffer
{
	int64 count;
	int64 capacity;
	int64 head;
	pgbson **documents;
} BsonFirstLastNRingBuffer;

typedef struct BsonFirstLastNState
{
	int32 vl_len_;
	BsonFirstLastNParameters parameters;
	BsonFirstLastNRingBuffer buffer;
} BsonFirstLastNState;

static MemoryContext FirstLastNAggregateContext(FunctionCallInfo fcinfo);
static BsonFirstLastNState * NewFirstLastNState(int64 limit);
static void AppendDocumentToRingBuffer(BsonFirstLastNRingBuffer *buffer, int64 limit,
									   pgbson *document);
static Datum FirstLastNTransition(FunctionCallInfo fcinfo, bool isLast);
static Datum FirstLastNCombine(FunctionCallInfo fcinfo, bool isLast);
static pgbson * SerializeFirstLastNState(const BsonFirstLastNState *state);
static Size EstimateFirstLastNSerializedSize(const BsonFirstLastNRingBuffer *buffer,
											 Size metadataSize);
static void CheckFirstLastNSerializedSize(Size size);
static BsonFirstLastNState * DeserializeFirstLastNState(pgbson *serialized);
static const bson_value_t * ReadFirstLastNField(bson_iter_t *iterator,
												const char *name, bson_type_t type);

extern bool BsonTextUseJsonRepresentation;

PG_FUNCTION_INFO_V1(bson_firstn_with_expr_transition);
PG_FUNCTION_INFO_V1(bson_lastn_with_expr_transition);
PG_FUNCTION_INFO_V1(bson_firstn_lastn_with_expr_final);
PG_FUNCTION_INFO_V1(bson_firstn_with_expr_combine);
PG_FUNCTION_INFO_V1(bson_lastn_with_expr_combine);
PG_FUNCTION_INFO_V1(bson_firstn_lastn_serialize);
PG_FUNCTION_INFO_V1(bson_firstn_lastn_deserialize);
PG_FUNCTION_INFO_V1(bsonfirstlastnstate_in);
PG_FUNCTION_INFO_V1(bsonfirstlastnstate_out);
PG_FUNCTION_INFO_V1(bsonfirstlastnstate_send);
PG_FUNCTION_INFO_V1(bsonfirstlastnstate_recv);

Datum
bson_firstn_with_expr_transition(PG_FUNCTION_ARGS)
{
	bool isLast = false;
	return FirstLastNTransition(fcinfo, isLast);
}


Datum
bson_lastn_with_expr_transition(PG_FUNCTION_ARGS)
{
	bool isLast = true;
	return FirstLastNTransition(fcinfo, isLast);
}


Datum
bson_firstn_lastn_with_expr_final(PG_FUNCTION_ARGS)
{
	FirstLastNAggregateContext(fcinfo);
	BsonFirstLastNState *state = PG_ARGISNULL(0) ? NULL :
								 (BsonFirstLastNState *) PG_GETARG_POINTER(0);
	pgbson_writer writer;
	pgbson_array_writer arrayWriter;
	PgbsonWriterInit(&writer);
	PgbsonWriterStartArray(&writer, "", 0, &arrayWriter);

	if (state != NULL)
	{
		const BsonFirstLastNParameters *parameters = &state->parameters;
		const BsonFirstLastNRingBuffer *buffer = &state->buffer;
		pgbsonelement expression;
		PgbsonToSinglePgbsonElement(parameters->inputExpression, &expression);
		BsonExpressionState parsedExpression = { 0 };
		ParseBsonExpressionState(&parsedExpression, &expression.bsonValue,
								 parameters->variableSpec, parameters->collation);

		MemoryContext evaluationContext = AllocSetContextCreate(CurrentMemoryContext,
																"first/last N evaluation",
																ALLOCSET_DEFAULT_SIZES);
		for (int64 index = 0; index < buffer->count; index++)
		{
			CHECK_FOR_INTERRUPTS();
			pgbson *document = buffer->documents[(buffer->head + index) %
												 buffer->capacity];
			if (document == NULL)
			{
				PgbsonArrayWriterWriteNull(&arrayWriter);
			}
			else
			{
				MemoryContext oldContext = MemoryContextSwitchTo(evaluationContext);
				ExpressionLifetimeTracker tracker = { 0 };
				ExpressionResultPrivate resultPrivate = { 0 };
				resultPrivate.tracker = &tracker;
				resultPrivate.variableContext.parent =
					parsedExpression.variableContext;
				ExpressionResult result = { { 0 }, false, false, resultPrivate };
				bool isNullOnEmpty = true;
				EvaluateAggregationExpressionData(parsedExpression.expressionData,
												  document, &result, isNullOnEmpty);
				MemoryContextSwitchTo(oldContext);
				if (result.value.value_type == BSON_TYPE_EOD)
				{
					PgbsonArrayWriterWriteNull(&arrayWriter);
				}
				else
				{
					PgbsonArrayWriterWriteValue(&arrayWriter, &result.value);
				}
				MemoryContextReset(evaluationContext);
			}

			/* Count evaluated values, NULLs, and array keys, not source documents. */
			uint32 evaluatedSize = PgbsonArrayWriterGetSize(&arrayWriter);
			if (evaluatedSize > BSON_MAX_ALLOWED_SIZE_INTERMEDIATE)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERMEDIATERESULTTOOLARGE),
								errmsg(
									"Size %u is larger than maximum size allowed for an intermediate document %u",
									evaluatedSize, BSON_MAX_ALLOWED_SIZE_INTERMEDIATE)));
			}
		}
		MemoryContextDelete(evaluationContext);
	}

	PgbsonWriterEndArray(&writer, &arrayWriter);
	PG_RETURN_POINTER(PgbsonWriterGetPgbson(&writer));
}


Datum
bson_firstn_with_expr_combine(PG_FUNCTION_ARGS)
{
	bool isLast = false;
	return FirstLastNCombine(fcinfo, isLast);
}


Datum
bson_lastn_with_expr_combine(PG_FUNCTION_ARGS)
{
	bool isLast = true;
	return FirstLastNCombine(fcinfo, isLast);
}


Datum
bson_firstn_lastn_serialize(PG_FUNCTION_ARGS)
{
	PG_RETURN_BYTEA_P((bytea *) SerializeFirstLastNState(
						  (BsonFirstLastNState *) PG_GETARG_POINTER(0)));
}


Datum
bson_firstn_lastn_deserialize(PG_FUNCTION_ARGS)
{
	MemoryContext aggregateContext = FirstLastNAggregateContext(fcinfo);
	bytea *bytes = PG_GETARG_BYTEA_PP(0);
	pgbson *serialized = PgbsonInitFromBuffer(VARDATA_ANY(bytes), VARSIZE_ANY_EXHDR(
												  bytes));
	MemoryContext oldContext = MemoryContextSwitchTo(aggregateContext);
	BsonFirstLastNState *state = DeserializeFirstLastNState(serialized);
	MemoryContextSwitchTo(oldContext);
	PG_RETURN_POINTER(state);
}


Datum
bsonfirstlastnstate_in(PG_FUNCTION_ARGS)
{
	char *input = PG_GETARG_CSTRING(0);
	pgbson *serialized = IsBsonHexadecimalString(input) ?
						 PgbsonInitFromHexadecimalString(input) : PgbsonInitFromJson(
		input);
	PG_RETURN_POINTER(DeserializeFirstLastNState(serialized));
}


Datum
bsonfirstlastnstate_out(PG_FUNCTION_ARGS)
{
	pgbson *serialized = SerializeFirstLastNState(
		(BsonFirstLastNState *) PG_GETARG_POINTER(0));
	PG_RETURN_CSTRING(BsonTextUseJsonRepresentation ?
					  PgbsonToCanonicalExtendedJson(serialized) :
					  PgbsonToHexadecimalString(serialized));
}


Datum
bsonfirstlastnstate_send(PG_FUNCTION_ARGS)
{
	return bson_firstn_lastn_serialize(fcinfo);
}


Datum
bsonfirstlastnstate_recv(PG_FUNCTION_ARGS)
{
	StringInfo buffer = (StringInfo) PG_GETARG_POINTER(0);
	pgbson *serialized = PgbsonInitFromBuffer(buffer->data + buffer->cursor,
											  buffer->len - buffer->cursor);
	BsonFirstLastNState *state = DeserializeFirstLastNState(serialized);
	buffer->cursor = buffer->len;
	PG_RETURN_POINTER(state);
}


static MemoryContext
FirstLastNAggregateContext(FunctionCallInfo fcinfo)
{
	MemoryContext aggregateContext;
	if (!AggCheckCallContext(fcinfo, &aggregateContext))
	{
		ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
						errmsg("First/last N function called outside aggregation")));
	}
	return aggregateContext;
}


static BsonFirstLastNState *
NewFirstLastNState(int64 limit)
{
	if (limit <= 0)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("Invalid first/last N limit")));
	}
	BsonFirstLastNState *state = palloc0(sizeof(BsonFirstLastNState));
	SET_VARSIZE(state, sizeof(BsonFirstLastNState));
	state->parameters.limit = limit;
	return state;
}


/*
 * Appends an owned BSON copy (or NULL), evicting the oldest entry at limit.
 * Capacity starts at min(limit, FIRST_LAST_N_INITIAL_CAPACITY) on first append,
 * then doubles up to limit.
 * Example: limit=3; the first append allocates capacity=3. head marks the oldest
 * entry, and retained order wraps around the physical slots starting at head.
 *
 *   append   physical slots   head   count   retained order
 *   A        [A, -, -]          0      1     [A]
 *   B        [A, B, -]          0      2     [A, B]
 *   C        [A, B, C]          0      3     [A, B, C]
 *   D        [D, B, C]          1      3     [B, C, D]
 *   E        [D, E, C]          2      3     [C, D, E]
 *   F        [D, E, F]          0      3     [D, E, F]
 *
 * '-' denotes unused storage, not a retained NULL. Appending D frees A,
 * advances head to 1, and temporarily decrements count to 2. The new tail is
 * (head + count)%capacity=(1 + 2)%3=0, reusing the evicted slot.
 * firstN callers stop after C; lastN callers continue through D, E, and F.
 * Growth precedes the first eviction, while head is zero, so no rearrangement
 * is needed. Callers must keep limit positive and unchanged, and allocate
 * in the buffer's owning memory context.
 */
static void
AppendDocumentToRingBuffer(BsonFirstLastNRingBuffer *buffer, int64 limit,
						   pgbson *document)
{
	if (buffer->count == limit)
	{
		/* At N entries, evict the oldest and make room for the new tail. */
		if (buffer->documents[buffer->head] != NULL)
		{
			/* Free the evicted document; NULL slots have nothing to release. */
			pfree(buffer->documents[buffer->head]);
		}
		buffer->head = (buffer->head + 1) % buffer->capacity;
		buffer->count--;
	}
	else if (buffer->count == buffer->capacity)
	{
		/* Storage is full but below N; grow without discarding entries. */
		int64 capacity = Min(limit, Max(FIRST_LAST_N_INITIAL_CAPACITY,
										buffer->capacity * 2));
		if ((uint64) capacity > MaxAllocSize / sizeof(pgbson *))
		{
			/* The pointer array would exceed a single allocation's limit. */
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("Too many retained first/last N documents")));
		}
		buffer->capacity = capacity;

		/* Allocate on first use; otherwise expand the existing array. */
		buffer->documents = buffer->documents == NULL ?
							palloc(buffer->capacity * sizeof(pgbson *)) :
							repalloc(buffer->documents, buffer->capacity *
									 sizeof(pgbson *));
	}

	int64 tail = (buffer->head + buffer->count) % buffer->capacity;
	buffer->documents[tail] = document == NULL ? NULL : PgbsonCloneFromPgbson(document);
	buffer->count++;
}


static Datum
FirstLastNTransition(FunctionCallInfo fcinfo, bool isLast)
{
	MemoryContext aggregateContext = FirstLastNAggregateContext(fcinfo);
	BsonFirstLastNState *state = PG_ARGISNULL(0) ? NULL :
								 (BsonFirstLastNState *) PG_GETARG_POINTER(0);

	/* For $firstN we return early if limit count is reached, for $lastN
	 * we continue to track the last 'N' elements.
	 */
	if (state != NULL && !isLast && state->buffer.count == state->parameters.limit)
	{
		PG_RETURN_POINTER(state);
	}

	MemoryContext oldContext = MemoryContextSwitchTo(aggregateContext);
	if (state == NULL)
	{
		if (PG_ARGISNULL(2) || PG_ARGISNULL(3))
		{
			ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							errmsg(
								"First/last N requires a limit and input expression")));
		}
		state = NewFirstLastNState(PG_GETARG_INT64(2));
		state->parameters.inputExpression = PgbsonCloneFromPgbson(PG_GETARG_PGBSON(3));
		state->parameters.variableSpec = PG_ARGISNULL(4) ? NULL :
										 PgbsonCloneFromPgbson(PG_GETARG_PGBSON(4));
		state->parameters.collation = PG_ARGISNULL(5) ? NULL : text_to_cstring(
			PG_GETARG_TEXT_PP(5));
	}
	MemoryContextSwitchTo(oldContext);

	pgbson *document = PG_GETARG_MAYBE_NULL_PGBSON(1);
	MemoryContextSwitchTo(aggregateContext);
	AppendDocumentToRingBuffer(&state->buffer, state->parameters.limit, document);
	MemoryContextSwitchTo(oldContext);
	if (document != NULL)
	{
		PG_FREE_IF_COPY(document, 1);
	}
	PG_RETURN_POINTER(state);
}


static Datum
FirstLastNCombine(FunctionCallInfo fcinfo, bool isLast)
{
	MemoryContext aggregateContext = FirstLastNAggregateContext(fcinfo);
	const BsonFirstLastNState *left = PG_ARGISNULL(0) ? NULL :
									  (const BsonFirstLastNState *) PG_GETARG_POINTER(0);
	const BsonFirstLastNState *right = PG_ARGISNULL(1) ? NULL :
									   (const BsonFirstLastNState *) PG_GETARG_POINTER(1);
	if (left == NULL && right == NULL)
	{
		PG_RETURN_NULL();
	}
	if (left != NULL && right != NULL &&
		left->parameters.limit != right->parameters.limit)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg(
							"Cannot combine first/last N states with different limits")));
	}

	const BsonFirstLastNParameters *parameters = left == NULL ? &right->parameters :
												 &left->parameters;
	const int64 leftCount = left == NULL ? 0 : left->buffer.count;
	const int64 rightCount = right == NULL ? 0 : right->buffer.count;

	/* firstN favors left, lastN favors right; cap the other at N minus that count. */
	const int64 retainedLeftCount = isLast ?
									Min(leftCount, parameters->limit - rightCount) :
									leftCount;
	const int64 retainedRightCount = isLast ? rightCount :
									 Min(rightCount, parameters->limit - leftCount);

	int64 retainedCount = retainedLeftCount + retainedRightCount;
	if ((uint64) retainedCount > MaxAllocSize / sizeof(pgbson *))
	{
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("Too many retained first/last N documents")));
	}

	/* Input states can share pointer-backed storage outside this aggregate context. */
	MemoryContext oldContext = MemoryContextSwitchTo(aggregateContext);
	BsonFirstLastNState *combined = NewFirstLastNState(parameters->limit);
	combined->parameters.inputExpression = PgbsonCloneFromPgbson(
		parameters->inputExpression);
	combined->parameters.variableSpec = parameters->variableSpec == NULL ? NULL :
										PgbsonCloneFromPgbson(parameters->variableSpec);
	combined->parameters.collation = parameters->collation == NULL ? NULL :
									 pstrdup(parameters->collation);
	combined->buffer.capacity = retainedCount;
	if (retainedCount > 0)
	{
		combined->buffer.documents = palloc(retainedCount * sizeof(pgbson *));
	}

	const BsonFirstLastNState *inputs[] = { left, right };
	const int64 retainedCounts[] = { retainedLeftCount, retainedRightCount };
	for (int inputIndex = 0; inputIndex < 2; inputIndex++)
	{
		if (retainedCounts[inputIndex] == 0)
		{
			continue;
		}
		const BsonFirstLastNRingBuffer *buffer = &inputs[inputIndex]->buffer;

		/* lastN copies the retained suffix; firstN starts at the oldest entry. */
		int64 startIndex = isLast ? buffer->count - retainedCounts[inputIndex] : 0;
		for (int64 index = 0; index < retainedCounts[inputIndex]; index++)
		{
			CHECK_FOR_INTERRUPTS();
			AppendDocumentToRingBuffer(&combined->buffer, parameters->limit,
									   buffer->documents[(buffer->head + startIndex +
														  index) % buffer->capacity]);
		}
	}
	MemoryContextSwitchTo(oldContext);
	PG_RETURN_POINTER(combined);
}


static pgbson *
SerializeFirstLastNState(const BsonFirstLastNState *state)
{
	const BsonFirstLastNParameters *parameters = &state->parameters;
	const BsonFirstLastNRingBuffer *buffer = &state->buffer;
	pgbson_writer writer;
	pgbson_array_writer documents;
	PgbsonWriterInit(&writer);
	PgbsonWriterAppendInt32(&writer, "version", 7, 1);
	PgbsonWriterAppendInt64(&writer, "n", 1, parameters->limit);
	PgbsonWriterAppendDocument(&writer, "input", 5, parameters->inputExpression);
	if (parameters->variableSpec != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "variables", 9, parameters->variableSpec);
	}
	else
	{
		PgbsonWriterAppendNull(&writer, "variables", 9);
	}
	if (parameters->collation != NULL)
	{
		PgbsonWriterAppendUtf8(&writer, "collation", 9, parameters->collation);
	}
	else
	{
		PgbsonWriterAppendNull(&writer, "collation", 9);
	}

	Size serializedSize = EstimateFirstLastNSerializedSize(buffer,
														   PgbsonWriterGetSize(&writer));
	CheckFirstLastNSerializedSize(serializedSize);

	PgbsonWriterStartArray(&writer, "documents", 9, &documents);
	for (int64 index = 0; index < buffer->count; index++)
	{
		CHECK_FOR_INTERRUPTS();
		pgbson *document = buffer->documents[(buffer->head + index) % buffer->capacity];
		if (document == NULL)
		{
			PgbsonArrayWriterWriteNull(&documents);
		}
		else
		{
			PgbsonArrayWriterWriteDocument(&documents, document);
		}
	}
	PgbsonWriterEndArray(&writer, &documents);
	return PgbsonWriterGetPgbson(&writer);
}


static Size
EstimateFirstLastNSerializedSize(const BsonFirstLastNRingBuffer *buffer, Size
								 metadataSize)
{
	/*
	 * For {"fieldName":[{"v":1}]}, assume fieldName is at most 9 bytes.
	 * Array-field overhead is type (1) + name/NUL (9 + 1) + length (4)
	 * + terminator (1) = 16 bytes, excluding entries.
	 */
	const Size arrayFieldOverhead = 16;

	/*
	 * Its entry "0": {"v":1} adds type (1) + index/NUL (1 + 1) = 3 bytes.
	 * A 10-digit index needs 1 + 10 + 1 = 12 bytes; estimate 16 per entry.
	 * NULL entries also need their type and index, but no document payload.
	 */
	const Size entryOverhead = 16;
	Size serializedSize = metadataSize + arrayFieldOverhead +
						  (entryOverhead * buffer->count);

	/* Counting varlena headers adds conservative headroom beyond BSON payloads. */
	for (int64 index = 0; index < buffer->count; index++)
	{
		CHECK_FOR_INTERRUPTS();
		const pgbson *document = buffer->documents[(buffer->head + index) %
												   buffer->capacity];
		if (document != NULL)
		{
			serializedSize += VARSIZE(document);
		}
	}
	return serializedSize;
}


static void
CheckFirstLastNSerializedSize(Size size)
{
	/*
	 * Hex output uses 2 * BSON bytes + "BSONHEX" (7) + NUL (1).
	 * This also keeps BSON buffer growth below the 1 GiB allocation limit.
	 */
	Size maxSerializedSize = (MaxAllocSize - 8) / 2;
	if (size > maxSerializedSize)
	{
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("Serialized first/last N state is too large")));
	}
}


static const bson_value_t *
ReadFirstLastNField(bson_iter_t *iterator, const char *name, bson_type_t type)
{
	if (!bson_iter_next(iterator) || strcmp(bson_iter_key(iterator), name) != 0 ||
		(bson_iter_type(iterator) != type &&
		 !((strcmp(name, "variables") == 0 || strcmp(name, "collation") == 0) &&
		   bson_iter_type(iterator) == BSON_TYPE_NULL)))
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						errmsg("Invalid first/last N state field: %s", name)));
	}
	return bson_iter_value(iterator);
}


static BsonFirstLastNState *
DeserializeFirstLastNState(pgbson *serialized)
{
	PgbsonValidateInputBson(serialized, BSON_VALIDATE_NONE);
	bson_iter_t iterator;
	PgbsonInitIterator(serialized, &iterator);
	const bson_value_t *value = ReadFirstLastNField(&iterator, "version",
													BSON_TYPE_INT32);
	if (value->value.v_int32 != 1)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						errmsg("Unsupported first/last N state version")));
	}
	value = ReadFirstLastNField(&iterator, "n", BSON_TYPE_INT64);
	BsonFirstLastNState *state = NewFirstLastNState(value->value.v_int64);
	BsonFirstLastNParameters *parameters = &state->parameters;
	value = ReadFirstLastNField(&iterator, "input", BSON_TYPE_DOCUMENT);
	parameters->inputExpression = PgbsonInitFromBuffer((const
														char *) value->value.v_doc.data,
													   value->value.v_doc.data_len);
	pgbsonelement expression;
	PgbsonToSinglePgbsonElement(parameters->inputExpression, &expression);
	value = ReadFirstLastNField(&iterator, "variables", BSON_TYPE_DOCUMENT);
	if (value->value_type != BSON_TYPE_NULL)
	{
		parameters->variableSpec = PgbsonInitFromBuffer((const
														 char *) value->value.v_doc.data,
														value->value.v_doc.data_len);
	}
	value = ReadFirstLastNField(&iterator, "collation", BSON_TYPE_UTF8);
	if (value->value_type != BSON_TYPE_NULL)
	{
		parameters->collation = pnstrdup(value->value.v_utf8.str,
										 value->value.v_utf8.len);
	}
	value = ReadFirstLastNField(&iterator, "documents", BSON_TYPE_ARRAY);
	bson_iter_t documents;
	BsonValueInitIterator(value, &documents);
	while (bson_iter_next(&documents))
	{
		CHECK_FOR_INTERRUPTS();
		value = bson_iter_value(&documents);
		if (state->buffer.count == parameters->limit ||
			(value->value_type != BSON_TYPE_NULL && value->value_type !=
			 BSON_TYPE_DOCUMENT))
		{
			ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
							errmsg("Invalid documents in first/last N state")));
		}
		pgbson *document = value->value_type == BSON_TYPE_NULL ? NULL :
						   PgbsonInitFromBuffer((const char *) value->value.v_doc.data,
												value->value.v_doc.data_len);
		AppendDocumentToRingBuffer(&state->buffer, parameters->limit, document);
		if (document != NULL)
		{
			pfree(document);
		}
	}
	if (bson_iter_next(&iterator))
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						errmsg("Unexpected field in first/last N state")));
	}
	return state;
}
