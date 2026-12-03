/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/index_am/index_option_extension.h
 *
 * Lets an extension loaded through shared_preload_libraries add a top-level
 * option to index specifications. An index can use at most one such option;
 * the parsed option is in IndexDef.extensionOption. The server stores it with
 * the index, in IndexSpec.indexOptions, and compares it when deciding whether
 * a createIndexes request matches an existing index. The extension decides
 * what the option means; the index is otherwise built like any other index.
 *-------------------------------------------------------------------------
 */
#ifndef INDEX_OPTION_EXTENSION_H
#define INDEX_OPTION_EXTENSION_H

#include <postgres.h>

#include "metadata/index.h"

typedef struct IndexDef IndexDef;

/*
 * Keep the extension preloaded while any index stores its option. Without
 * it, the option is an unknown field: commands that reject unknown fields
 * fail, including sharding the collection, which recreates its indexes from
 * their stored specifications, and commands that accept unknown fields,
 * such as createIndexes with ignoreUnknownIndexOptions, ignore the option.
 */
typedef struct IndexOptionExtension
{
	const char *optionName;

	/*
	 * Optional. The value that means the same as omitting the option:
	 * BoolIndexOption_False or BoolIndexOption_True, or the zero value,
	 * BoolIndexOption_Undefined, for none. After validation, the parser
	 * removes a boolean option equal to this value, so it is neither stored
	 * nor compared. Keep the default the same in every version of the
	 * extension: whether an index stored the option depends on the default
	 * when the index was created, so a changed default makes existing indexes
	 * stop matching identical requests.
	 */
	BoolIndexOption defaultValue;

	/*
	 * Called after the built-in fields of an index specification that
	 * contains this option are parsed. That happens for each index in a
	 * createIndexes request, and again whenever the server parses an existing
	 * index's stored specification, for example to recreate the index when
	 * its collection is sharded.
	 *
	 * Raise an error if the option is invalid, alone or combined with the
	 * rest of indexDef.
	 *
	 * An error on a stored specification makes the command that parsed it
	 * fail, so decide only from what the stored specification contains (see
	 * MakeIndexSpecFromIndexDef), not from request-only fields such as
	 * "blocking" or from settings that can change, and have no side effects.
	 *
	 * collMod edits an existing index's stored specification directly, for
	 * example to rename the index or change its hidden or unique setting,
	 * without parsing it, so this callback cannot restrict those changes.
	 */
	void (*validateIndexDefFunc)(const IndexDef *indexDef);
} IndexOptionExtension;

/*
 * Register an additional index option while shared_preload_libraries is loading.
 * Keeps a separate copy of the struct and the option name.
 * Raises an error if the option name is used by DocumentDB or another extension.
 */
PGDLLEXPORT void RegisterIndexOptionExtension(const IndexOptionExtension *extension);

/*
 * Return a pointer to an IndexOptionExtension by its name, or NULL if not found.
 */
const IndexOptionExtension * GetIndexOptionExtensionByName(const char *optionName);

/*
 * Run the validation callback for the index definition's extension option, if
 * it has one.
 */
void ValidateIndexDefExtensionOption(const IndexDef *indexDef);

/*
 * Return whether the index definition's extension option equals the default
 * value that its extension declared.
 */
bool IsIndexDefExtensionOptionDefault(const IndexDef *indexDef);

#endif
