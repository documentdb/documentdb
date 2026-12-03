/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/index_am/index_option_extension.c
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>

#include <miscadmin.h>
#include <utils/memutils.h>

#include "commands/create_indexes.h"
#include "index_am/index_option_extension.h"

/*
 * Options are registered only while shared_preload_libraries loads, so a small
 * fixed array is enough.
 */
#define MAX_INDEX_OPTION_EXTENSIONS 8

static IndexOptionExtension
	IndexOptionExtensions[MAX_INDEX_OPTION_EXTENSIONS] = { 0 };

static int IndexOptionExtensionCount = 0;


void
RegisterIndexOptionExtension(const IndexOptionExtension *extension)
{
	if (!process_shared_preload_libraries_in_progress)
	{
		ereport(ERROR, (errmsg(
							"Index option extensions can only be registered during shared_preload_libraries")));
	}

	if (extension == NULL ||
		extension->optionName == NULL ||
		extension->optionName[0] == '\0')
	{
		ereport(ERROR, (errmsg(
							"Index option extensions must have a nonempty option name")));
	}

	const char *optionName = extension->optionName;

	if (extension->validateIndexDefFunc == NULL)
	{
		ereport(ERROR, (errmsg(
							"Index option extension '%s' must specify a validation callback",
							optionName)));
	}

	if (IsBuiltinIndexOptionName(optionName))
	{
		ereport(ERROR, (errmsg("Index option '%s' is reserved by DocumentDB",
							   optionName)));
	}

	if (GetIndexOptionExtensionByName(optionName) != NULL)
	{
		ereport(ERROR, (errmsg("Index option '%s' is already registered", optionName)));
	}

	if (IndexOptionExtensionCount >= MAX_INDEX_OPTION_EXTENSIONS)
	{
		ereport(ERROR, (errmsg("At most %d index option extensions can be registered",
							   MAX_INDEX_OPTION_EXTENSIONS)));
	}

	IndexOptionExtension registered = *extension;
	registered.optionName = MemoryContextStrdup(TopMemoryContext, optionName);

	IndexOptionExtensions[IndexOptionExtensionCount] = registered;
	IndexOptionExtensionCount++;
}


const IndexOptionExtension *
GetIndexOptionExtensionByName(const char *optionName)
{
	for (int i = 0; i < IndexOptionExtensionCount; i++)
	{
		if (strcmp(IndexOptionExtensions[i].optionName, optionName) == 0)
		{
			return &IndexOptionExtensions[i];
		}
	}
	return NULL;
}


void
ValidateIndexDefExtensionOption(const IndexDef *indexDef)
{
	if (indexDef->extensionOption == NULL)
	{
		return;
	}

	indexDef->extensionOption->extension->validateIndexDefFunc(indexDef);
}


bool
IsIndexDefExtensionOptionDefault(const IndexDef *indexDef)
{
	if (indexDef->extensionOption == NULL)
	{
		return false;
	}

	BoolIndexOption defaultValue = indexDef->extensionOption->extension->defaultValue;
	const bson_value_t *value = &indexDef->extensionOption->element.bsonValue;
	return defaultValue != BoolIndexOption_Undefined &&
		   value->value_type == BSON_TYPE_BOOL &&
		   value->value.v_bool == (defaultValue == BoolIndexOption_True);
}
