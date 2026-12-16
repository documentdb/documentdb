-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 3800;
SET documentdb.next_collection_index_id TO 3800;

-- A BSON regex value given to $regex accepts the same flags as $options
-- (i, m, s, u, x), as in MongoDB: s makes "." match a newline and x ignores
-- unescaped whitespace and "#" comments in the pattern.
--
-- Collection "single" has a single-path index on "a", "composite" a
-- composite one, and "noindex" none: all three must return the same rows.
SET documentdb.defaultUseCompositeOpClass TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently('rxflags_db',
  '{ "createIndexes": "single", "indexes": [ { "key": { "a": 1 }, "name": "a_1" } ] }', TRUE);
SET documentdb.defaultUseCompositeOpClass TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently('rxflags_db',
  '{ "createIndexes": "composite", "indexes": [ { "key": { "a": 1 }, "name": "a_1" } ] }', TRUE);
RESET documentdb.defaultUseCompositeOpClass;
SELECT documentdb_api.create_collection('rxflags_db', 'noindex');

SELECT COUNT(*) FROM (
  SELECT documentdb_api.insert_one('rxflags_db', c, d::bson)
  FROM unnest(ARRAY['single', 'composite', 'noindex']) c,
       unnest(ARRAY[
         '{ "_id": 1, "a": "foo\nbar" }',
         '{ "_id": 2, "a": "foobar" }',
         '{ "_id": 3, "a": "FOO\nBAR" }',
         '{ "_id": 4, "a": "ab" }',
         '{ "_id": 5, "a": "a b" }',
         '{ "_id": 6, "a": "foo bar" }'
       ]) d
) i;

-- The JSON input reads { "$regex": ..., "$options": ... } as a legacy regex
-- literal, so a { "a": { "$regex": <value> [, "$options": <options>] } }
-- filter is built here. regex is the JSON of the value: a string or a
-- { "$regularExpression": ... }.
CREATE FUNCTION rxflags_dollar_regex(regex text, options text DEFAULT NULL,
                                     options_first bool DEFAULT false) RETURNS bson
LANGUAGE sql AS $$
  SELECT bson_build_document('a'::text, CASE
    WHEN options IS NULL THEN
      bson_build_document('$regex'::text, ('{ "": ' || regex || ' }')::bson)
    WHEN options_first THEN
      bson_build_document('$options'::text, options, '$regex'::text, ('{ "": ' || regex || ' }')::bson)
    ELSE
      bson_build_document('$regex'::text, ('{ "": ' || regex || ' }')::bson, '$options'::text, options)
    END)
$$;

-- The rows of a filter on each collection, an index forced where there is one.
-- The find spec is inlined as a constant so that it is planned like a query
-- sent by a driver.
CREATE FUNCTION rxflags_ids(coll text, filter bson) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  PERFORM set_config('documentdb.forceDisableSeqScan', (coll <> 'noindex')::text, true);
  EXECUTE format($q$SELECT string_agg(bson_get_value_text(d.document, '_id'), ',' ORDER BY bson_get_value_text(d.document, '_id')::int)
                    FROM (SELECT document FROM bson_aggregation_find('rxflags_db', %L::bson)) d$q$,
                 bson_to_bson_hex(bson_build_document('find'::text, coll, 'filter'::text, filter))::text)
    INTO r;
  RETURN coalesce(r, '');
END $$;

CREATE TABLE rxflags_filters (id serial, f bson);
INSERT INTO rxflags_filters (f) VALUES
  -- $regex with a BSON regex value: s, x and combined flags
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "s" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "is" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^foo.bar", "options": "s" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "a b", "options": "" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "a b", "options": "x" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^a b$", "options": "x" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^a\\ b$", "options": "x" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^a # comment\nb$", "options": "x" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^f o o . b a r$", "options": "imsx" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^bar", "options": "m" } }')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "^bar", "options": "msu" } }')),
  -- a BSON regex value without flags combined with $options, in either order
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "" } }', 's')),
  (rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "" } }', 's', true)),
  -- $regex with a string and $options (unchanged)
  (rxflags_dollar_regex('"foo.bar"', 's')),
  (rxflags_dollar_regex('"a b"', 'x')),
  (rxflags_dollar_regex('"f o o . b a r"', 'msix', true)),
  -- a bare BSON regex value and regexes inside $in / $nin / $all (unchanged)
  ('{ "a": { "$regularExpression": { "pattern": "foo.bar", "options": "s" } } }'),
  ('{ "a": { "$regularExpression": { "pattern": "^a b$", "options": "x" } } }'),
  ('{ "a": { "$in": [ { "$regularExpression": { "pattern": "foo.bar", "options": "s" } } ] } }'),
  ('{ "a": { "$in": [ { "$regularExpression": { "pattern": "^a b$", "options": "x" } } ] } }'),
  ('{ "a": { "$nin": [ { "$regularExpression": { "pattern": "foo.bar", "options": "s" } } ] } }'),
  ('{ "a": { "$all": [ { "$regularExpression": { "pattern": "^a b$", "options": "x" } } ] } }');

-- Expected (MongoDB): "foo.bar" matches 6, with s also 1, with is also 3;
-- "a b" matches 5, with x it is "ab" and matches 4; an escaped space or a
-- comment ended by a newline keeps working under x.
SELECT id, f AS filter,
       rxflags_ids('noindex', f) AS noindex,
       rxflags_ids('single', f) = rxflags_ids('noindex', f) AS single_ok,
       rxflags_ids('composite', f) = rxflags_ids('noindex', f) AS composite_ok
FROM rxflags_filters ORDER BY id;

-- Filters that cannot use an index: $not of a $regex with a BSON regex value
-- (MongoDB: 2,3,4,5) and $regexMatch with a BSON regex value (unchanged;
-- MongoDB: 1,6 and 4).
SELECT f AS filter, rxflags_ids('noindex', f) AS noindex
FROM unnest(ARRAY[
  bson_build_document('a'::text, bson_build_document('$not'::text,
    bson_get_value(rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "s" } }'), 'a'))),
  '{ "$expr": { "$regexMatch": { "input": "$a", "regex": { "$regularExpression": { "pattern": "foo.bar", "options": "s" } } } } }',
  '{ "$expr": { "$regexMatch": { "input": "$a", "regex": { "$regularExpression": { "pattern": "^a b$", "options": "x" } } } } }'
]::bson[]) f;

\set VERBOSITY terse
-- Flags other than i, m, s, u and x are still rejected (bson input drops flags
-- unknown to libbson, so l, which it keeps, stands in for them).
SELECT rxflags_ids('noindex', rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo", "options": "l" } }'));
SELECT rxflags_ids('noindex', rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo", "options": "sl" } }'));
SELECT rxflags_ids('noindex', rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo", "options": "xl" } }'));
SELECT rxflags_ids('noindex', rxflags_dollar_regex('"foo"', 'g'));

-- Flags on the BSON regex value together with $options are still rejected.
SELECT rxflags_ids('noindex', rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "s" } }', 'x'));
SELECT rxflags_ids('noindex', rxflags_dollar_regex('{ "$regularExpression": { "pattern": "foo.bar", "options": "s" } }', 'x', true));
\set VERBOSITY default

DROP FUNCTION rxflags_ids;
DROP FUNCTION rxflags_dollar_regex;
DROP TABLE rxflags_filters;
SELECT documentdb_api.drop_database('rxflags_db');
