-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api, documentdb_api_catalog, documentdb_core;
SET documentdb.next_collection_id TO 9050300;
SET documentdb.next_collection_index_id TO 9050300;

\set additional_info '{"host":"status-host","version":"8.0.0","pid":{"$numberLong":"42"},"uptime":{"$numberDouble":"12.345"},"uptimeMillis":{"$numberLong":"12345"},"uptimeEstimate":{"$numberLong":"12"},"ok":0,"unknown":"ignored"}'

-- Preserve the identity values, numeric types, and all default sections.
SELECT bson_dollar_project(server_status('{"serverStatus":1}', :'additional_info'), '{"localTime":0}') AS server_status;

-- Generate process and localTime even when additionalInfo supplies different types.
WITH before_request AS MATERIALIZED (
    SELECT floor(extract(epoch FROM clock_timestamp()) * 1000)::bigint AS start_millis
), response AS MATERIALIZED (
    SELECT start_millis, server_status('{}',
        bson_dollar_add_fields(:'additional_info'::bson, '{"process":false,"localTime":false}')) AS document
    FROM before_request
)
SELECT bson_dollar_project(document, '{"process":1,"localTimeType":{"$type":"$localTime"}}') AS generated_fields,
    (bson_to_json_string(document)::text::jsonb -> 'localTime' -> '$date' ->> '$numberLong')::bigint
        BETWEEN start_millis AND floor(extract(epoch FROM clock_timestamp()) * 1000)::bigint AS current_local_time
FROM response;

-- Version diagnostics are opt-in, including when a toggle is repeated.
SELECT spec, bson_dollar_project(server_status(spec::bson, :'additional_info'),
    '{"_id":0,"documentdbType":{"$type":"$documentdb"},"binaryVersionType":{"$type":"$documentdb.binaryVersion"}}')
FROM (VALUES
    ('{"documentdb":false}'),
    ('{"documentdb":true}'),
    ('{"documentdb":true,"documentdb":false}'),
    ('{"documentdb":false,"documentdb":true}')
) AS cases(spec);

-- Section toggles use BSON truthiness; the command value and unknown fields are ignored.
SELECT spec, bson_dollar_project(server_status(spec::bson, :'additional_info'),
    '{"_id":0,"assertsType":{"$type":"$asserts"},"mirroredReadsType":{"$type":"$mirroredReads"},"ok":1}')
FROM (VALUES
    ('{"serverStatus":false,"asserts":false,"mirroredReads":false}'),
    ('{"asserts":0,"mirroredReads":0}'),
    ('{"asserts":{"$numberLong":"0"},"mirroredReads":{"$numberDouble":"0.0"}}'),
    ('{"asserts":{"$numberDecimal":"-0E+3"},"mirroredReads":null}'),
    ('{"asserts":{"$undefined":true},"mirroredReads":{"$undefined":true}}'),
    ('{"asserts":-1,"mirroredReads":0.5}'),
    ('{"asserts":"","mirroredReads":""}'),
    ('{"asserts":[],"mirroredReads":{}}'),
    ('{"asserts":{"$numberDecimal":"1E-6176"},"mirroredReads":{"$numberDecimal":"1"}}'),
    ('{"asserts":false,"asserts":true,"mirroredReads":true,"mirroredReads":false}'),
    ('{"asserts":true,"asserts":false,"mirroredReads":false,"mirroredReads":true}'),
    ('{"mirroredReads":1,"mirroredReads":0}'),
    ('{"unknown":false}')
) AS cases(spec);

SELECT bson_dollar_project(server_status(
    '{"asserts":0,"connections":0,"extra_info":0,"globalLock":0,"locks":0,"logicalSessionRecordCache":0,"mem":0,"metrics":0,"network":0,"opcounters":0,"opcountersRepl":0,"storageEngine":0,"transactions":0,"catalogStats":0}',
    :'additional_info'), '{"host":0,"version":0,"process":0,"pid":0,"uptime":0,"uptimeMillis":0,"uptimeEstimate":0,"localTime":0}');

SELECT server_status(NULL, :'additional_info');
SELECT server_status('{}', NULL);
SELECT server_status('{}', '{}');
SELECT server_status('{}', '{"host":1}');
SELECT server_status('{}', '{"host":"first","host":"second"}');
