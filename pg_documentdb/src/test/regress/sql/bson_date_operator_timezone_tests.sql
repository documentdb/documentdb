-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_api_catalog,documentdb_core;
SET documentdb.next_collection_id TO 25910000;
SET documentdb.next_collection_index_id TO 25910000;

-- M008D is error code 40517; psql output alone would not show the code.
CREATE FUNCTION pg_temp.project_sqlstate(document text, expression text)
RETURNS text LANGUAGE plpgsql AS $$
BEGIN
	PERFORM bson_dollar_project(document::bson, format('{ "result": %s }', expression)::bson);
	RETURN '00000';
EXCEPTION WHEN OTHERS THEN
	RETURN SQLSTATE;
END;
$$;

-- A constant timezone fails when the expression is parsed, a field path fails per document.
WITH operators(op) AS (
	VALUES ('$year'), ('$month'), ('$week'), ('$dayOfYear'), ('$dayOfMonth'), ('$dayOfWeek'),
		   ('$isoWeekYear'), ('$isoWeek'), ('$isoDayOfWeek'),
		   ('$hour'), ('$minute'), ('$second'), ('$millisecond')
), documents(doc) AS (
	VALUES ('{ "date": { "$date": "2024-06-15T12:30:45Z" }, "number": 5, "string": "UTC" }')
)
SELECT op,
	   pg_temp.project_sqlstate(doc, format('{ "%s": { "date": "$date", "timezone": 5 } }', op)) AS constant_number,
	   pg_temp.project_sqlstate(doc, format('{ "%s": { "date": "$date", "timezone": [ "UTC" ] } }', op)) AS constant_array,
	   pg_temp.project_sqlstate(doc, format('{ "%s": { "date": "$date", "timezone": "$number" } }', op)) AS field_number,
	   pg_temp.project_sqlstate(doc, format('{ "%s": { "date": "$date", "timezone": "$string" } }', op)) AS field_string,
	   pg_temp.project_sqlstate(doc, format('{ "%s": { "date": "$date", "timezone": null } }', op)) AS constant_null
FROM operators, documents
ORDER BY op;
