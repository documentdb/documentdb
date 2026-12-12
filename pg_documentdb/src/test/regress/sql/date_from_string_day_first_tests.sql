-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 4400;
SET documentdb.next_collection_index_id TO 4400;

-- compare with MongoDB, which reads these strings as UTC
SET TimeZone TO 'UTC';

-- $dateFromString without format: day-first dates with a time part (dd-mm-YYYYTHH:MM:SS)
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "13-01-2024T04:00:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "31-12-1999T23:59:59"} } }');

-- with milliseconds
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.123"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.123Z"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.12"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.5Z"} } }');

-- with zone designator or UTC offset
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00Z"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00+01:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00+0100"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00-05:30"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.123+01:00"} } }');

-- with the timezone argument
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00", "timezone": "Europe/Ljubljana"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00", "timezone": "+02:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.123", "timezone": "America/New_York"} } }');

-- zone information in the string together with the timezone argument is an error
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00Z", "timezone": "Europe/Ljubljana"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00+01:00", "timezone": "+02:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00.123Z", "timezone": "Europe/Ljubljana"} } }');

-- the value is read day-first, so a month greater than 12 is an error
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "01-13-2024T04:00:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "01-13-2024T04:00:00", "onError": "invalid"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "29-02-2023T04:00:00", "onError": "invalid"} } }');

-- the same strings are still parsed through onError when valid
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024T04:00:00", "onError": "invalid"} } }');

-- existing formats are unchanged
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "10-01-2024"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2024-01-10T04:00:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2024-01-10T04:00:00.123"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2024-01-10T04:00:00.123Z"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2024-01-10T04:00:00Z"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2024-01-10T04:00:00+01:00"} } }');
select * from bson_dollar_project('{}','{"result": {"$dateFromString": {"dateString": "2024-01-10 04:00:00"} } }');

-- from a document field
select * from bson_dollar_project('{"dateString": "10-01-2024T04:00:00"}','{"result": {"$dateFromString": {"dateString": "$dateString"} } }');
