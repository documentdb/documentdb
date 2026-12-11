/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/collation/collation.c
 *
 * Implementation of the backend query generation for pipelines.
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <unicode/ures.h>
#include <unicode/uloc.h>
#include <unicode/ucnv.h>
#include <unicode/ucol.h>
#include <unicode/ustring.h>
#include "mb/pg_wchar.h"
#include <utils/hsearch.h>
#include <utils/memutils.h>
#include <unicode/umachine.h>
#include <common/hashfn.h>

#include "io/bson_core.h"
#include "lib/stringinfo.h"
#include "utils/documentdb_errors.h"
#include "collation/collation.h"

#define ALPHABET_SIZE 26

extern bool UseBsonUtf8ForCollationSortKeys;

typedef struct
{
	char collationString[MAX_ICU_COLLATION_LENGTH];
	UCollator *collator;
} ucollator_cache_entry;


typedef enum CollationField
{
	CollationField_Locale = 1 << 0,
	CollationField_Strength = 1 << 1,
	CollationField_CaseLevel = 1 << 2,
	CollationField_CaseFirst = 1 << 3,
	CollationField_NumericOrdering = 1 << 4,
	CollationField_Backwards = 1 << 5,
	CollationField_Normalization = 1 << 6,
	CollationField_Alternate = 1 << 7,
	CollationField_MaxVariable = 1 << 8,
} CollationField;


static UConverter *icu_converter = NULL;
static int icu_converter_encoding;

/*
 *
 * Pre-initialized 2D array that represents `locale` string. Array[0][0] represents locale 'aa', Array[0][1] represents locale 'ab' and so on.
 * Note that locales are case-sensitive.
 *
 * Following are the meaning of the array values:
 *
 * ' ' -> locale does not exist. E.g., in this matrix below, locale 'aa' does not exists and so on.
 * 't' -> Locale exists, and no other locale starts with the corresponding two letter locale. E.g., locale 'am' exists
 *      but, no other locale starts with prefix 'am'.
 * '<Capital Letter>' -> Locale exists with a prefix represented by the locale matrix.
 *
 * For example, code 'A' represents either 'fr' or 'fr_CA'.
 * So, when we look up code for locale prefix 'fr' and get a code 'A', we know that the locale could only be 'fr' or 'fr_CA'.
 * With the help of this matrix we can efficiently tell,
 *  (1) fr is supported, when we get code 'A' and check that the input code length is 2.
 *  (2) fr_CA is supported, when we get code 'A', and we do a string comparison with 'fr_CA' when code length > 2
 *  (3) fr_US is not supported, when we get code 'A', and we do a string comparison with 'fr_CA' when code length > 2
 * The same logic applies for all the following special codes. There are some three letter codes that follow the same framework.
 *
 * 'A' -> fr, fr_CA
 * 'B' -> dsb
 * 'C' -> xx, xx@collation=compat [ar]
 * 'D' -> de, de@collation=search, de@collation=phonebook, de@collation=eor, de_AT, de_AT@collation=phonebook
 * 'E' -> en, en_US_POSIX, en_US
 * 'F' -> fa, fa_AF
 * 'G' -> bs, bs@collation=search, bs_Cyrl
 * 'H' -> ha, haw
 * 'I' -> fi, fil, fi@collation=search, fi@collation=traditional
 * 'J' -> ja, ja@collation=unihan
 * 'K' -> ko, kok, ko@collation=search, ko@collation=searchjl, ko@collation=unihan
 * 'L' -> sr, sr_Latin, sr_Latn@collation=search
 * 'M' -> lkt
 * 'N' -> smn, smn@collation=search
 * 'O' -> hsb
 * 'P' -> xx, xx@collation=phonetic [ln]
 * 'Q' -> es, es@collation=search, es@collation=traditional
 * 'R' -> chr
 * 'S' -> xx, xx@collation=search  [az, ca, hr, cs, da, fo, gl, he, is, kl, se, nb, sk, sv, tr, yi]
 * 'T' -> xx, xx@collation=traditional [bn, kn, vi]
 * 'W' -> wae
 * 'Y' -> si, si@collation=dictionary
 * 'Z' -> zh, zh@collation=big5han, zh@collation=gb2312han, zh@collation=unihan, zh@collation=zhuyin, zh_Hant
 */
char supported_locale_codes[ALPHABET_SIZE][ALPHABET_SIZE] = {
	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* a */
	{ ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ',
	  ' ', ' ', 'C', 't', ' ', ' ', ' ', ' ', ' ', ' ', 'S' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* b */ { ' ', ' ', ' ', ' ', 't', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', 'T', 't',
			  ' ', ' ', ' ', 'G', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* c */ { 'S', ' ', ' ', ' ', ' ', ' ', ' ', 'R', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', 'S', ' ', ' ', ' ', ' ', ' ', 't', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* d */ { 'S', ' ', ' ', ' ', 'D', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', 'B', ' ', ' ', ' ', ' ', ' ', ' ', 't' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* e */ { ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ', 'E', 't',
			  ' ', ' ', ' ', 'Q', 't', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* f */ { 'F', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'I', ' ', ' ', ' ', ' ', ' ', 'S',
			  ' ', ' ', 'A', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* g */ { 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'S', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* h */ { 'H', ' ', ' ', ' ', 'S', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', 'S', 'O', ' ', 't', ' ', ' ', ' ', 't', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* i */ { ' ', ' ', ' ', 't', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', 'S', 't', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* j */ { 'J', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* k */ { 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'M', 'S', 't', 'T', 'K',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* l */ { ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'C', ' ', ' ', 'P', 't',
			  ' ', ' ', ' ', ' ', 't', ' ', 't', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* m */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 't', 't', ' ', 't', ' ',
			  ' ', ' ', 't', 't', 't', ' ', ' ', ' ', ' ', 't', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* n */ { ' ', 'S', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ', 'S', ' ',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* o */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ',
			  ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* p */ { 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ',
			  ' ', ' ', ' ', 't', 't', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* q */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* r */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 't',
			  ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* s */ { ' ', ' ', ' ', ' ', 'S', ' ', ' ', ' ', 'Y', ' ', 'S', 't', 'N', ' ', ' ',
			  ' ', 't', 'L', ' ', ' ', ' ', 'S', 't', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* t */ { 't', ' ', ' ', ' ', 't', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', 't',
			  ' ', ' ', 'S', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* u */ { ' ', ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ',
			  ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* v */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'T', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* w */ { 'W', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* x */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* y */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'S', ' ', ' ', ' ', ' ', ' ', 't',
			  ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' },

	/*         p    q    r    s    t    u    v    w    x    y    z  */

	/*         a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
	/* z */ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'Z', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			  ' ', ' ', ' ', ' ', ' ', 't', ' ', ' ', ' ', ' ', ' ' }

	/*         p    q    r    s    t    u    v    w    x    y    z  */
};

static HTAB *collation_cache = NULL;

static ucollator_cache_entry * LookupUCollatorCache(const char *collationString);
static void GenerateICULocaleAndExtractCollationOption(char *inputLocale, char **locale,
													   char **collationOptionString);

inline static void CheckCollationInputParamType(bson_type_t expectedType, bson_type_t
												foundType, const char *paramName);
inline static void CheckDuplicateCollationField(uint32 *seenFields, CollationField field,
												const char *fieldName);
inline static void CheckCollationStringNoEmbeddedNul(const bson_value_t *value,
													 const char *fieldName);

inline static bool CheckIfValidLocale(const char *locale);
inline static void ThrowInvalidLocaleError(const char *locale);
static int32_t icu_to_uchar_core(UChar **buff_uchar, UChar *scratch,
								 int32_t scratchCapacity, const char *buff,
								 size_t nbytes);

/*
 *  This takes a collation document and convert to postgres locale string
 *  e.g., en-u-ks-level1-kc-false-kf-upper-kn-false, and use that to perform
 *  comparisons.
 *
 *  See for conversion details: https://www.postgresql.org/docs/current/collation.html
 */
void
ParseAndGetCollationString(const bson_value_t *collationValue, const char *colationString)
{
	bson_iter_t docIter;
	BsonValueInitIterator(collationValue, &docIter);

	char *locale = NULL;     /* required */
	char *collationOptionString = NULL;             /* @collation value in locale, optional, default = NULL */
	int strength = 3;               /* optional, default = 3 */
	const char *caseFirst = NULL;   /* optional, default = off */
	bool caseLevel = false;         /* optional, default = false */
	bool numericOrdering = false;   /* optional, default = false */
	bool backwards = false;         /* optional, default = false */
	bool normalization = false;     /* optional, default = false */
	const char *alternate = NULL;   /* optional, default non-ignorable */
	const char *maxVariable = NULL; /* optional, ICU default punct */

	char *inputLocale = NULL;    /* required */
	uint32 seenFields = 0;
	while (bson_iter_next(&docIter))
	{
		const char *key = bson_iter_key(&docIter);
		const bson_value_t value = *bson_iter_value(&docIter);

		if (strcmp(key, "locale") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_UTF8, value.value_type, "locale");
			CheckDuplicateCollationField(&seenFields, CollationField_Locale, "locale");
			CheckCollationStringNoEmbeddedNul(&value, "locale");

			inputLocale = value.value.v_utf8.str;

			if (strcmp(inputLocale, "simple") == 0)
			{
				/* 'simple' locale is used specify simple binary comparison. It's a no-op */
				/* since postgres ICU will pick default. */
				continue;
			}

			CheckIfValidLocale(inputLocale);
		}
		else if (strcmp(key, "strength") == 0)
		{
			if (!BsonValueIsNumber(&value))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_TYPEMISMATCH), errmsg(
									"Collation strength must be numeric, got %s",
									BsonTypeName(value.value_type))));
			}

			CheckDuplicateCollationField(&seenFields, CollationField_Strength,
										 "strength");

			strength = BsonValueAsInt32Clamped(&value);

			if (strength < 1 || strength > 5)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
									"Collation strength must resolve to a value from 1 to 5, got %s",
									BsonValueToJsonForLogging(&value))));
			}
		}
		else if (strcmp(key, "caseLevel") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_BOOL, value.value_type, "caseLevel");
			CheckDuplicateCollationField(&seenFields, CollationField_CaseLevel,
										 "caseLevel");

			caseLevel = value.value.v_bool;
		}
		else if (strcmp(key, "caseFirst") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_UTF8, value.value_type, "caseFirst");
			CheckDuplicateCollationField(&seenFields, CollationField_CaseFirst,
										 "caseFirst");
			CheckCollationStringNoEmbeddedNul(&value, "caseFirst");

			caseFirst = value.value.v_utf8.str;

			if (strcmp(caseFirst, "off") == 0)
			{
				caseFirst = NULL;

				/* No op, as default for ICU is false. We could have also added "-kf-false" */
			}
			else if (strcmp(caseFirst, "upper") != 0 && strcmp(caseFirst, "lower") != 0)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
									"Collation caseFirst must be 'upper', 'lower', or 'off', got '%s'",
									caseFirst)));
			}
		}
		else if (strcmp(key, "numericOrdering") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_BOOL, value.value_type,
										 "numericOrdering");
			CheckDuplicateCollationField(&seenFields, CollationField_NumericOrdering,
										 "numericOrdering");

			numericOrdering = value.value.v_bool;
		}
		else if (strcmp(key, "backwards") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_BOOL, value.value_type,
										 "backwards");
			CheckDuplicateCollationField(&seenFields, CollationField_Backwards,
										 "backwards");

			backwards = value.value.v_bool;
		}
		else if (strcmp(key, "normalization") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_BOOL, value.value_type,
										 "normalization");
			CheckDuplicateCollationField(&seenFields, CollationField_Normalization,
										 "normalization");

			normalization = value.value.v_bool;
		}
		else if (strcmp(key, "alternate") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_UTF8, value.value_type, "alternate");
			CheckDuplicateCollationField(&seenFields, CollationField_Alternate,
										 "alternate");
			CheckCollationStringNoEmbeddedNul(&value, "alternate");

			alternate = value.value.v_utf8.str;

			if (strcmp(alternate, "non-ignorable") == 0)
			{
				/* ICU default; no -ka- needed. */
				alternate = NULL;
			}
			else if (strcmp(alternate, "shifted") != 0)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
									"Collation field 'alternate' must be one of 'non-ignorable' or 'shifted', got '%s'.",
									alternate)));
			}
		}
		else if (strcmp(key, "maxVariable") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_UTF8, value.value_type, "maxVariable");
			CheckDuplicateCollationField(&seenFields, CollationField_MaxVariable,
										 "maxVariable");
			CheckCollationStringNoEmbeddedNul(&value, "maxVariable");

			maxVariable = value.value.v_utf8.str;

			if (strcmp(maxVariable, "punct") == 0)
			{
				/* ICU default when alternate is shifted; no -kv- needed. */
				maxVariable = NULL;
			}
			else if (strcmp(maxVariable, "space") != 0)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
									"Collation field 'maxVariable' must be one of 'punct' or 'space', got '%s'.",
									maxVariable)));
			}
		}
		else if (strcmp(key, "version") == 0)
		{
			CheckCollationInputParamType(BSON_TYPE_UTF8, value.value_type, "version");

			/* Accept source metadata; comparisons use the installed ICU version. */
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_UNKNOWNBSONFIELD), errmsg(
								"Unknown collation field '%s'",
								key)));
		}
	}

	/* locale is required; without it ICU silently falls back to "und". */
	if (inputLocale == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414), errmsg(
							"Collation specification is missing the required 'locale' field.")));
	}

	/* ICU ignores unsupported locales and picks default, and so do we. This string is not used in SQL query so safe from SQL injection */
	StringInfoData icuCollation = { 0 };
	icuCollation.data = (char *) colationString;
	icuCollation.maxlen = MAX_ICU_COLLATION_LENGTH;

	GenerateICULocaleAndExtractCollationOption(inputLocale, &locale,
											   &collationOptionString);

	/* Validate the whole spec before emitting an empty tag for binary comparison. */
	if (locale != NULL && strcmp(locale, "simple") == 0)
	{
		icuCollation.data[0] = '\0';
		return;
	}

	appendStringInfo(&icuCollation, "%s-u-", (locale == NULL) ? "und" : locale);

	if (collationOptionString != NULL)
	{
		appendStringInfo(&icuCollation, "co-%s-", collationOptionString);
	}

	if (strength < 5)
	{
		appendStringInfo(&icuCollation, "ks-level%d", strength);
	}
	else
	{
		appendStringInfo(&icuCollation, "ks-identic");
	}

	if (caseFirst != NULL)
	{
		appendStringInfo(&icuCollation, "-kf-%s", caseFirst);
	}

	if (caseLevel)
	{
		appendStringInfo(&icuCollation, "-kc-true");
	}

	if (numericOrdering)
	{
		appendStringInfo(&icuCollation, "-kn-true");
	}

	if (normalization)
	{
		appendStringInfo(&icuCollation, "-kk-true");
	}

	if (backwards)
	{
		appendStringInfo(&icuCollation, "-kb-true");
	}

	/* ICU kv only has meaning when ka-shifted is in effect. */
	if (alternate != NULL)
	{
		appendStringInfo(&icuCollation, "-ka-%s", alternate);

		if (maxVariable != NULL)
		{
			appendStringInfo(&icuCollation, "-kv-%s", maxVariable);
		}
	}
}


/*
 *  Compares two strings using an ICU collation string. The code
 *  follows same logic as how postgres performs ICU based string
 *  comparison given an ICU standard collation string (e.g., en-u-kf-upper-kr-grek)
 *
 *  Reference: https://unicode-org.github.io/icu-docs/apidoc/dev/icu4c/ucol_8h.html
 */
int
StringCompareWithCollation(const char *left, uint32_t leftLength,
						   const char *right, uint32_t rightLength, const
						   char *collationStr)
{
	ucollator_cache_entry *collation_entry = LookupUCollatorCache(collationStr);

	UErrorCode status = U_ZERO_ERROR;

	/* Reference: varstr_cmp() in varlena.c */
	int result = ucol_strcollUTF8(collation_entry->collator,
								  left, leftLength,
								  right, rightLength, &status);

	if (U_FAILURE(status))
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Collation aware string comparison failed for collation language tag: %s",
							collationStr),
						errdetail_log(
							"Collation aware string comparison failed for collation language tag: %s",
							collationStr)));
	}

	return result;
}


/*
 * Generate a collation-aware sort key from UTF-8 BSON text. The returned length
 * excludes the terminating zero. *sortKey points into scratch when it fits;
 * otherwise the caller must pfree the allocated buffer.
 */
int32_t
GetCollationSortKey(const char *collationString, const char *string,
					int32_t stringLength, uint8_t *scratch, int32_t scratchCapacity,
					uint8_t **sortKey)
{
	ucollator_cache_entry *collation_entry = LookupUCollatorCache(collationString);

	UChar ucharScratch[COLLATION_SORT_KEY_SCRATCH_BYTES];
	UChar *uchar;
	int32_t ulen = icu_to_uchar_core(&uchar, ucharScratch,
									 COLLATION_SORT_KEY_SCRATCH_BYTES,
									 string, stringLength);

	int32_t keyLength = ucol_getSortKey(collation_entry->collator, uchar, ulen,
										scratch, scratchCapacity);
	if (keyLength > scratchCapacity)
	{
		/* Scratch too small: allocate the exact size and regenerate. */
		*sortKey = palloc(keyLength);
		ucol_getSortKey(collation_entry->collator, uchar, ulen, *sortKey, keyLength);
	}
	else
	{
		*sortKey = scratch;
	}

	if (uchar != ucharScratch)
	{
		pfree(uchar);
	}

	if (keyLength <= 0)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Failed to generate collation sort key for collation language tag: %s",
							collationString)));
	}

	/* keyLength counts ICU's terminating zero, which the key itself never contains. */
	return keyLength - 1;
}


/*
 *  Checks is a locale is supported, otherwise, throws error.
 */
inline static bool
CheckIfValidLocale(const char *locale)
{
	int localeLength = strlen(locale);
	if (strlen(locale) < 2)
	{
		ThrowInvalidLocaleError(locale);
	}

	/* All locales start with two lower case letters. Locale names are case sensitive. */
	int x = locale[0] - 'a';
	int y = locale[1] - 'a';

	if (x < 0 || y < 0 || x > 25 || y > 25)
	{
		ThrowInvalidLocaleError(locale);
	}

	char code = supported_locale_codes[x][y];

	if (localeLength == 2 && code != ' ')
	{
		/* Happy path, since most collation are two letter codes */
		return true;
	}

	const char *localeSuffix = locale + 2;

	switch (code)
	{
		case 'E':
		{
			if (strcmp(localeSuffix, "_US") == 0 ||
				strcmp(localeSuffix, "_US_POSIX") == 0)
			{
				return true;
			}
			break;
		}

		case 'A':
		{
			if (strcmp(localeSuffix, "_CA") == 0)
			{
				return true;
			}
			break;
		}

		case 'B':
		{
			if (strcmp(localeSuffix, "b") == 0)
			{
				return true;
			}
			break;
		}

		case 'C':
		{
			if (strcmp(localeSuffix, "@collation=compat") == 0)
			{
				return true;
			}
			break;
		}

		case 'D':
		{
			if (strcmp(localeSuffix, "@collation=compat") == 0 ||
				strcmp(localeSuffix, "@collation=phonebook") == 0 ||
				strcmp(localeSuffix, "@collation=eor") == 0 ||
				strcmp(localeSuffix, "_AT") == 0 ||
				strcmp(localeSuffix, "_AT@collation=phonebook") == 0)
			{
				return true;
			}
			break;
		}

		case 'F':
		{
			if (strcmp(localeSuffix, "_AF") == 0)
			{
				return true;
			}
			break;
		}

		case 'G':
		{
			if (strcmp(localeSuffix, "_Cyrl") == 0 ||
				strcmp(localeSuffix, "@collation=search") == 0)
			{
				return true;
			}
			break;
		}

		case 'H':
		{
			if (strcmp(localeSuffix, "w") == 0)
			{
				return true;
			}
			break;
		}

		case 'I':
		{
			if (strcmp(localeSuffix, "l") == 0 ||
				strcmp(localeSuffix, "@collation=search") == 0 ||
				strcmp(localeSuffix, "@collation=traditional") == 0)
			{
				return true;
			}
			break;
		}

		case 'J':
		{
			if (strcmp(localeSuffix, "@collation=unihan") == 0)
			{
				return true;
			}
			break;
		}

		case 'K':
		{
			if (strcmp(localeSuffix, "k") == 0 ||
				strcmp(localeSuffix, "@collation=search") == 0 ||
				strcmp(localeSuffix, "@collation=searchjl") == 0 ||
				strcmp(localeSuffix, "@collation=unihan") == 0)
			{
				return true;
			}
			break;
		}

		case 'L':
		{
			if (strcmp(localeSuffix, "_Latn") == 0 ||
				strcmp(localeSuffix, "_Latn@collation=search") == 0)
			{
				return true;
			}
			break;
		}

		case 'M':
		{
			if (strcmp(localeSuffix, "t") == 0)
			{
				return true;
			}
			break;
		}

		case 'N':
		{
			if (strcmp(localeSuffix, "n") == 0 ||
				strcmp(localeSuffix, "n@collation=search") == 0)
			{
				return true;
			}
			break;
		}

		case 'O':
		{
			if (strcmp(localeSuffix, "b") == 0)
			{
				return true;
			}
			break;
		}

		case 'P':
		{
			if (strcmp(localeSuffix, "@collation=phonetic") == 0)
			{
				return true;
			}
			break;
		}

		case 'Q':
		{
			if (strcmp(localeSuffix, "@collation=search") == 0 ||
				strcmp(localeSuffix, "@collation=traditional") == 0)
			{
				return true;
			}
			break;
		}

		case 'R':
		{
			if (strcmp(localeSuffix, "r") == 0)
			{
				return true;
			}
			break;
		}

		case 'S':
		{
			if (strcmp(localeSuffix, "@collation=search") == 0)
			{
				return true;
			}
			break;
		}

		case 'T':
		{
			if (strcmp(localeSuffix, "@collation=traditional") == 0)
			{
				return true;
			}
			break;
		}

		case 'W':
		{
			if (strcmp(localeSuffix, "e") == 0)
			{
				return true;
			}
			break;
		}

		case 'Y':
		{
			if (strcmp(localeSuffix, "@collation=dictionary") == 0)
			{
				return true;
			}
			break;
		}

		case 'Z':
		{
			if (strcmp(localeSuffix, "_Hant") == 0 ||
				strcmp(localeSuffix, "@collation=big5han") == 0 ||
				strcmp(localeSuffix, "@collation=gb2312han") == 0 ||
				strcmp(localeSuffix, "@collation=unihan") == 0 ||
				strcmp(localeSuffix, "@collation=zhuyin") == 0)
			{
				return true;
			}
			break;
		}

		default:
		{
			break;
		}
	}

	ThrowInvalidLocaleError(locale);
	return false;
}


/*
 *  Throws error for unsupported locales.
 */
pg_noreturn static inline void
ThrowInvalidLocaleError(const char *locale)
{
	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
						"Unsupported collation locale '%s'",
						locale)));
}


/*
 *  Checks the input type of the parameters of the collation spec document against the expected types.
 */
inline static void
CheckCollationInputParamType(bson_type_t expectedType, bson_type_t foundType, const
							 char *paramName)
{
	if (expectedType == foundType)
	{
		return;
	}

	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_TYPEMISMATCH), errmsg(
						"Collation %s must have type %s, got %s",
						paramName, BsonTypeName(expectedType), BsonTypeName(foundType)),
					errdetail_log(
						"Collation %s must have type %s, got %s",
						paramName, BsonTypeName(expectedType), BsonTypeName(foundType))));
}


inline static void
CheckDuplicateCollationField(uint32 *seenFields, CollationField field,
							 const char *fieldName)
{
	if ((*seenFields & field) != 0)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40413), errmsg(
							"Duplicate collation field '%s'",
							fieldName)));
	}

	*seenFields |= field;
}


inline static void
CheckCollationStringNoEmbeddedNul(const bson_value_t *value, const char *fieldName)
{
	if (memchr(value->value.v_utf8.str, '\0', value->value.v_utf8.len) != NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
							"Collation %s contains a null character",
							fieldName)));
	}
}


/*
 * Cache that live the lifetime of a backend process and caches a Ucollator object for performing
 * collation related operations. Open a collator object can be expensive and hence we create this cache.
 * When the backend process dies all memory associated with the collator cache is cleaned up.
 *
 * This is inspired by lookup_collation_cache() in pg_locale.c
 */
static ucollator_cache_entry *
LookupUCollatorCache(const char *collationString)
{
	ucollator_cache_entry *cache_entry;
	bool found;

	/* HASH_STRINGS must not truncate distinct tags to the same cache key. */
	if (strlen(collationString) >= MAX_ICU_COLLATION_LENGTH)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Collation language tag exceeds the maximum supported length of %d bytes",
							MAX_ICU_COLLATION_LENGTH - 1)));
	}

	if (collation_cache == NULL)
	{
		/* First time through, initialize the hash table */
		HASHCTL ctl;
		memset(&ctl, 0, sizeof(ctl));

		ctl.keysize = MAX_ICU_COLLATION_LENGTH;
		ctl.entrysize = sizeof(ucollator_cache_entry);
		ctl.hcxt = CacheMemoryContext;
		collation_cache = hash_create("Collator cache", 100, &ctl,
									  HASH_ELEM | HASH_STRINGS | HASH_CONTEXT);
	}

	cache_entry = hash_search(collation_cache, collationString, HASH_ENTER, &found);
	if (!found)
	{
		UErrorCode status = U_ZERO_ERROR;
		UCollator *collator = ucol_open(collationString, &status);

		if (U_FAILURE(status) || collator == NULL)
		{
			if (collator != NULL)
			{
				ucol_close(collator);
			}

			bool removed = false;
			hash_search(collation_cache, collationString, HASH_REMOVE, &removed);
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg(
								"Collation is not supported by ICU for collation language tag: %s",
								collationString),
							errdetail_log(
								"Collation is not supported by ICU for collation language tag: %s",
								collationString)));
		}

		cache_entry->collator = collator;
	}

	return cache_entry;
}


/*
 * For some collation we need to do additional processing to generate the language-tag-syntax locale from the input locale.
 * For example, en_US and en_US_POSIX needs to be converted to en-us and en-us-posix.
 * Similarly, for input locales with options like @collation, we need to extract the collation option
 * and generate the language-tag-syntax locale.
 */
static void
GenerateICULocaleAndExtractCollationOption(char *inputLocale, char **locale,
										   char **collationOptionString)
{
	if (inputLocale == NULL)
	{
		return;
	}

	/* Split on '@': locale is before '@', option value after '='. */
	char *atSign = strchr(inputLocale, '@');
	char *equalSign = strchr(inputLocale, '=');

	if (equalSign != NULL)
	{
		*collationOptionString = equalSign + 1;
	}

	if (atSign != NULL)
	{
		int localeLen = atSign - inputLocale;
		*locale = pnstrdup(inputLocale, localeLen);
	}
	else if (equalSign != NULL)
	{
		int localeLen = equalSign - inputLocale;
		*locale = pnstrdup(inputLocale, localeLen);
	}
	else
	{
		/*
		 * Copy rather than alias inputLocale: the '_' -> '-' conversion below
		 * rewrites the locale in place, and inputLocale points directly into the
		 * caller's BSON buffer (the collation spec's "locale" value). Mutating it
		 * would corrupt the original spec, which breaks any path that re-parses
		 * the spec later (e.g. the remote dynamic cursor worker re-parsing a spec
		 * the coordinator already parsed, turning "en_US" into an invalid
		 * "en-US").
		 */
		*locale = pstrdup(inputLocale);
	}

	/* conversion type 2: replace '_' with '-' in locale string */
	/* Example: for inputLocale = "en_US", locale = "en-US" */
	for (size_t i = 0; i < strlen(*locale); i++)
	{
		char *currentChar = *locale + i;
		if (*currentChar == '_')
		{
			*currentChar = '-';
		}
	}
}


/*
 * BSON stores UTF-8 even when the PostgreSQL database uses a different encoding.
 * Decode it as UTF-8 so sort keys agree with StringCompareWithCollation.
 */
static void
init_icu_converter(void)
{
	int encoding = UseBsonUtf8ForCollationSortKeys ? PG_UTF8 : GetDatabaseEncoding();
	if (icu_converter != NULL && icu_converter_encoding == encoding)
	{
		return;
	}

	const char *icuEncodingName = get_encoding_name_for_icu(encoding);
	if (icuEncodingName == NULL)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("encoding \"%s\" not supported by ICU",
						pg_encoding_to_char(encoding))));
	}

	UErrorCode status = U_ZERO_ERROR;
	UConverter *conv = ucnv_open(icuEncodingName, &status);
	if (U_FAILURE(status))
	{
		ereport(ERROR,
				(errmsg("could not open ICU converter for encoding \"%s\": %s",
						icuEncodingName, u_errorName(status))));
	}

	if (icu_converter != NULL)
	{
		ucnv_close(icu_converter);
	}

	icu_converter = conv;
	icu_converter_encoding = encoding;
}


/*
 * Ported from pg_locale.c in Postgres 17:
 * See https://github.com/postgres/postgres/blob/REL_17_STABLE/src/backend/utils/adt/pg_locale.c#L2758
 * Convert the given source string into a UChar string, stored in dest, and
 * return the length (in UChars).
 */
static int32_t
uchar_convert(UConverter *converter, UChar *dest, int32_t destlen,
			  const char *src, int32_t srclen)
{
	UErrorCode status = U_ZERO_ERROR;
	int32_t ulen;

	status = U_ZERO_ERROR;
	ulen = ucnv_toUChars(converter, dest, destlen, src, srclen, &status);
	if (U_FAILURE(status))
	{
		ereport(ERROR,
				(errmsg("%s failed: %s", "ucnv_toUChars", u_errorName(status))));
	}
	return ulen;
}


/*
 * Ported from pg_locale.c in Postgres 17:
 * See https://github.com/postgres/postgres/blob/REL_17_STABLE/src/backend/utils/adt/pg_locale.c#L2758
 * Convert BSON text (buff, nbytes, needn't be nul-terminated) into UChars.
 * *buff_uchar points into 'scratch' when it fits, else a palloc'd buffer
 * the caller must pfree.
 */
static int32_t
icu_to_uchar_core(UChar **buff_uchar, UChar *scratch, int32_t scratchCapacity,
				  const char *buff, size_t nbytes)
{
	init_icu_converter();

	UErrorCode status = U_ZERO_ERROR;
	int32_t len_uchar = ucnv_toUChars(icu_converter, scratch, scratchCapacity,
									  buff, nbytes, &status);
	if (status == U_BUFFER_OVERFLOW_ERROR)
	{
		/* Scratch too small: allocate the exact size (plus terminator) and retry. */
		*buff_uchar = palloc((len_uchar + 1) * sizeof(**buff_uchar));
		return uchar_convert(icu_converter, *buff_uchar, len_uchar + 1, buff, nbytes);
	}

	if (U_FAILURE(status))
	{
		ereport(ERROR,
				(errmsg("%s failed: %s", "ucnv_toUChars", u_errorName(status))));
	}

	*buff_uchar = scratch;
	return len_uchar;
}
