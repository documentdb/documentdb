-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Kept separate from bson_aggregation_date_operators_tests so that it runs on every PostgreSQL
-- version: test_mutate_17 and test_mutate_18 exclude that suite, and %L parsing goes through to_timestamp.
SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;
SET citus.next_shard_id TO 5910000;
SET documentdb.next_collection_id TO 5910;
SET documentdb.next_collection_index_id TO 5910;

-- Run in UTC because $dateFromString currently applies the session timezone to the parsed string, even with a 'Z' suffix or a numeric timezone argument.
SET timezone TO 'UTC';

-- milliseconds keep their leading zeros: .005 is 5 ms, and .050 and .05 are 50 ms
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2021-01-11T12:53:12.005Z", "format": "%Y-%m-%dT%H:%M:%S.%LZ"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2021-01-11T12:53:12.050Z", "format": "%Y-%m-%dT%H:%M:%S.%LZ"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2021-01-11T12:53:12.05Z", "format": "%Y-%m-%dT%H:%M:%S.%LZ"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2021-01-11T12:53:12.099Z"} } }');

-- %L cannot be combined with the ISO week-date parts %G, %V, and %u, so the ISO branch of
-- ConstructDateStringFromParts always receives millisecond 0. Add ISO %L cases here if this is ever allowed.
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2017-1-1 .005", "format": "%G-%V-%u .%L"} } }');

-- a naive dateString with a numeric timezone offset keeps its milliseconds
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2017-02-09T03:35:02.055", "timezone": "+0530"} } }');

-- $dateToString output round-trips through $dateFromString for milliseconds below 100
select * from bson_dollar_project('{"d": {"$date": {"$numberLong": "1610369592007"}}}','{"result": {"$eq": [{"$dateFromString": {"dateString": {"$dateToString": {"date": "$d"}}}}, "$d"] } }');
select * from bson_dollar_project('{"d": {"$date": {"$numberLong": "1610369592070"}}}','{"result": {"$eq": [{"$dateFromString": {"dateString": {"$dateToString": {"date": "$d"}}}}, "$d"] } }');

RESET timezone;
