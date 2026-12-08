-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;
SET citus.next_shard_id TO 17771000;
SET documentdb.next_collection_id TO 177710;
SET documentdb.next_collection_index_id TO 177710;

--------------------------------------Need $jsonSchema--------------------------------------
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"a": {"bsonType": "int"}}}}, "validationLevel": "strict", "validationAction": "error"}');

SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col", "documents":[{"_id":"1", "a":1}]}');
-- required not supported yet, so this should be inserted
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col", "documents":[{"_id":"2", "b":1}]}');
-- type mismatch
SELECT documentdb_api.insert('schema_validation_insertion','{"insert":"col", "documents":[{"_id":"3", "a":"hello"}]}');
-- batch insert
SELECT documentdb_api.insert('schema_validation_insertion','{"insert":"col", "documents":[{"_id":"4", "a":2},{"_id":"5", "a":3}, {"_id":"6", "a":"tt"}]}');
-- 0 documents should be inserted
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col') ORDER BY shard_key_value, object_id;
-- set validationAction to warn
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col', '{"collMod":"col", "validationAction": "warn"}');
SELECT documentdb_api.insert('schema_validation_insertion','{"insert":"col", "documents":[{"_id":"7", "a":"hello"}]}');
-- 1 document should be inserted
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col') ORDER BY shard_key_value, object_id;

---------------------------------------------Need top level operator-----------------------------------------------------
-- $expr
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col1", "validator": { "$expr": {"$eq": [ "$a", "$b" ] } } }');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col1", "documents":[{"_id":"1", "a":1, "b":1, "c":1}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col1", "documents":[{"_id":"2", "a":3, "b":1, "c":2}]}');

-- $and
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col2", "validator": { "$and": [ { "a": { "$gt": 2 } }, {"$jsonSchema": {"bsonType": "object", "properties": {"a": {"bsonType": "int", "maximum":5}}}} ] } }');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col2", "documents":[{"_id":"1", "a":4}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col2", "documents":[{"_id":"2", "a":1}]}');
-- expect to throw error as 6 > 5 (maximum)
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col2", "documents":[{"_id":"3", "a":6}]}');
set documentdb.enableBypassDocumentValidation to off;
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col2", "documents":[{"_id":"2", "a":1}], "bypassDocumentValidation": true}');
set documentdb.enableBypassDocumentValidation to on;
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col2", "documents":[{"_id":"2", "a":1}], "bypassDocumentValidation": true}');

---------------------------------------------simple case-----------------------------------------------------
-- field 
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col3", "validator": {"a":{"$type":"int"}}}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col3", "documents":[{"_id":"1", "a":1}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col3", "documents":[{"_id":"2", "a":"hello"}]}');

--$merge
SELECT documentdb_api.insert('schema_validation_insertion','{"insert":"col_", "documents":[{"_id":"1001","a":"world"}]}');
SELECT documentdb_api.insert('schema_validation_insertion','{"insert":"col_", "documents":[{"_id":"1002","a":2}]}');
select documentdb_api.insert('schema_validation_insertion', '{"insert":"col_", "documents":[{"_id":"1003","a":11}]}');
-- whenNotMatch is insert
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id":"1001"}}, {"$merge" : { "into": "col3" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id":"1002"}}, {"$merge" : { "into": "col3" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;
-- WhenNotMatched is discard
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id":"1003"}}, {"$merge" : { "into": "col3", "whenNotMatched": "discard" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

-- whenMatched is merge
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col_", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":22}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "merge" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

---- don't throw error as source and target schema is same
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col_", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"merge_same"}}}]}');
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"merge_same"}}}],"bypassDocumentValidation": true}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "merge" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

---- throw error as source and target schema is different since key is same but value is different
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":22}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "merge" }} ], "cursor": { "batchSize": 1 } }', 4294967294);


-- whenMatched is replace
select documentdb_api.update('schema_validation_insertion', '{"update":"col_", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":222, "b":1}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "replace" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

---- don't throw error as source and target schema is same
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col_", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"replace_same"}}}]}');
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"replace_same"}}}],"bypassDocumentValidation": true}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "replace" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

---- throw error as source and target schema is different 
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":222, "b":1}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "replace" }} ], "cursor": { "batchSize": 1 } }', 4294967294);



-- validationLevel is moderate
select documentdb_api.update('schema_validation_insertion', '{"update":"col_", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"test"}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "merge" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col3', '{"collMod":"col3", "validationLevel": "moderate"}');
select documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"test_3"}}}]}');
select documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"test_3"}}}], "bypassDocumentValidation": true}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "merge" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

select documentdb_api.update('schema_validation_insertion', '{"update":"col_", "updates":[{"q":{"_id":"1002"},"u":{"$set":{"a":"ttt"}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "_id": "1002" }}, {"$merge" : { "into": "col3", "whenMatched": "replace" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;

--$out
select documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col5"}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "a": { "$type": "string" }}}, {"$out": "col5" } ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col5') ORDER BY shard_key_value, object_id;
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "a": { "$type": "int" }}}, {"$out": "col5" } ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col5') ORDER BY shard_key_value, object_id;
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col5', '{"collMod":"col5", "validator": {"a":{"$type":"int"}}}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "a": { "$type": "string" }}}, {"$out" : "col5" } ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_", "pipeline": [ { "$match": { "a": { "$type": "int" }}}, {"$out" : "col5" } ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col5') ORDER BY shard_key_value, object_id;

-- sharded collection test
SELECT documentdb_api.shard_collection('schema_validation_insertion', 'col3', '{ "a": "hashed" }', false);
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col3", "documents":[{"_id":"1", "a":"hello"}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col3", "documents":[{"_id":"2", "a":5}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col3", "documents":[{"_id":"3", "a":2}, {"_id":"4", "a":3}, {"_id":"5", "a":4}, {"_id":"6", "a":"string"}]}');
-- 5 documents should be inserted
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;
-- set validationAction to warn
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col3', '{"collMod":"col3", "validationAction": "warn"}');
SELECT documentdb_api.insert('schema_validation_insertion','{"insert":"col3", "documents":[{"_id":"7", "a":"hello"}]}');
-- 6 document should be inserted
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3') ORDER BY shard_key_value, object_id;
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col3', '{"collMod":"col3", "validationLevel": "strict"}');


---------------------------------------------update-----------------------------------------------------
-- sharded collection test
-- will succeed as validationAction is warn
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a": 1},"u":{"$set":{"a":"one"}}}]}');
-- set validation action to error
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col3', '{"collMod":"col3", "validationAction": "error"}');
-- should throw error
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":4},"u":{"$set":{"a":"four"}}}]}');
-- should succeed
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":3},"u":{"$set":{"a":300}}}]}');
-- upsert succeeded
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":"abc"},"u":{"$set":{"_id":500, "a":500}}, "upsert":true}]}');
-- upsert failed
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":"abc"},"u":{"$set":{"a":"abcd"}}, "upsert":true}]}');
-- should succeed with bypassDocumentValidation
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":4},"u":{"$set":{"a":"four"}}}], "bypassDocumentValidation": true}');

-- multiple updates
-- throw error as multi update is not allowed on sharded collection
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":2},"u":{"$set":{"a":200}}, "multi":true} ]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3');

-- will throw error as validationLevel is strict
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":"four"},"u":{"$set":{"a":"fourty"}}} ]}');
-- moderate case
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col3', '{"collMod":"col3", "validationLevel": "moderate"}');
-- will succeed as validationLevel is moderate
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":"four"},"u":{"$set":{"a":"fourty"}}} ]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col3');
-- batch update
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col3", "updates":[{"q":{"a":500},"u":{"$set":{"a":5000}}}, {"q":{"a":"four"},"u":{"$set":{"a":"fourty"}}}, {"q":{"a":6},"u":{"$set":{"a":600, "_id":600}}, "upsert": true}, {"q":{"a":"string"},"u":{"$set":{"a":"str"}}, "upsert":true} ]}');
 
--unsharded collection test
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col4", "validator": {"a":{"$type":"int"}}, "validationLevel": "strict", "validationAction": "warn"}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col4", "documents":[{"_id":"1", "a":1}, {"_id":"2", "a":2}, {"_id":"3", "a":3}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col4", "documents":[{"_id":"4", "a":"hello"}]}');
-- will succeed as validationAction is warn
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":1},"u":{"$set":{"a":"one"}}}]}');
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col4', '{"collMod":"col4", "validationAction": "error"}');
-- should throw error
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":2},"u":{"$set":{"a":"one"}}}]}');
-- should succeed
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":3},"u":{"$set":{"a":300}}}]}');
-- upsert succeeded
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":"abc"},"u":{"$set":{"_id":500, "a":500}}, "upsert":true}]}');
-- upsert failed
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":"abc"},"u":{"$set":{"a":"abcd"}}, "upsert":true}]}');
-- should succeed with bypassDocumentValidation
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":2},"u":{"$set":{"a":"one"}}}], "bypassDocumentValidation": true}');

-- multiple updates
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":"one"},"u":{"$set":{"a":200}}, "multi":true} ]}');
-- will throw error 
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":300},"u":{"$set":{"a":"th"}}, "multi":true} ]}');

-- will throw error as validationLevel is strict
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":"hello"},"u":{"$set":{"a":"world"}}} ]}');
-- moderate case
SELECT documentdb_api.coll_mod('schema_validation_insertion', 'col4', '{"collMod":"col4", "validationLevel": "moderate"}');
-- will succeed as validationLevel is moderate
SELECT documentdb_api.update('schema_validation_insertion', '{"update":"col4", "updates":[{"q":{"a":"hello"},"u":{"$set":{"a":"ten"}}} ]}');

SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col4');

-------------------------------merge/out more case---------------------------------------------------------------
-- top level operator in schema information
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_merge_tar", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"a": {"bsonType": "int", "minimum": 5}}}}}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_source", "documents":[{"_id":"1", "a":5}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_source", "documents":[{"_id":"2", "a":2}]}');
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_source", "documents":[{"_id":"3", "a":"hello"}]}');

-- $merge 
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "1" }}, {"$merge" : { "into": "col_merge_tar", "whenNotMatched": "insert" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "2" }}, {"$merge" : { "into": "col_merge_tar", "whenNotMatched": "insert" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "3" }}, {"$merge" : { "into": "col_merge_tar", "whenNotMatched": "insert" }} ], "cursor": { "batchSize": 1 } }', 4294967294);

SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_merge_tar') ORDER BY shard_key_value, object_id;

-- merge with whenMatched
select documentdb_api.update('schema_validation_insertion', '{"update":"col_source", "updates":[{"q":{"_id":"1"},"u":{"$set":{"a":11, "b":1}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "1" }}, {"$merge" : { "into": "col_merge_tar", "whenMatched": "merge" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_merge_tar') ORDER BY shard_key_value, object_id;
select documentdb_api.update('schema_validation_insertion', '{"update":"col_source", "updates":[{"q":{"_id":"1"},"u":{"$set":{"a":111}, "$unset":{"b":""}}}]}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "1" }}, {"$merge" : { "into": "col_merge_tar", "whenMatched": "replace" }} ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_merge_tar') ORDER BY shard_key_value, object_id;

-- $out
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_out_tar", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"a": {"bsonType": "int", "maximum": 5}}}}}');
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "2" }}, {"$out" : "col_out_tar" } ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_out_tar') ORDER BY shard_key_value, object_id;
SELECT * FROM aggregate_cursor_first_page('schema_validation_insertion', '{ "aggregate": "col_source", "pipeline": [ { "$match": { "_id": "1" }}, {"$out" : "col_out_tar" } ], "cursor": { "batchSize": 1 } }', 4294967294);
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_out_tar') ORDER BY shard_key_value, object_id;

---------------------------------------------enum keyword------------------------------------------------------
-- Suppress the forwarded "creating collection" NOTICE (timing-sensitive in a distributed setup).
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_enum", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"status": {"enum": ["active", "inactive", "pending"]}, "score": {"enum": [1, 2, 3, null]}, "tags": {"enum": [["a"], ["a", "b"]]}}}}}');
RESET client_min_messages;
-- string in enum -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"1", "status":"active"}]}');
-- string not in enum -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"2", "status":"unknown"}]}');
-- int in enum -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"3", "score":2}]}');
-- null in enum -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"4", "score":null}]}');
-- int not in enum -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"5", "score":42}]}');
-- array deep equality match -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"6", "tags":["a", "b"]}]}');
-- array deep equality miss -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"7", "tags":["c"]}]}');
-- field absent -> enum on missing field is not enforced, succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum", "documents":[{"_id":"8"}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_enum') ORDER BY shard_key_value, object_id;

---------------------------------------------enum: numeric cross-type equality----------------------------------
-- enum [1,2,3]: numeric values compare equal across int/double/long/decimal representations
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_enum_num", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"score": {"enum": [1, 2, 3]}}}}}');
RESET client_min_messages;
-- int 2 -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_num", "documents":[{"_id":"1", "score":2}]}');
-- double 2.0 (cross-type) -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_num", "documents":[{"_id":"2", "score":{"$numberDouble":"2.0"}}]}');
-- long 2 (cross-type) -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_num", "documents":[{"_id":"3", "score":{"$numberLong":"2"}}]}');
-- decimal 2 (cross-type) -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_num", "documents":[{"_id":"4", "score":{"$numberDecimal":"2"}}]}');
-- double 2.5 (not in enum) -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_num", "documents":[{"_id":"5", "score":{"$numberDouble":"2.5"}}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_enum_num') ORDER BY shard_key_value, object_id;

---------------------------------------------enum: mixed-type deep equality-------------------------------------
-- enum with scalar, null, sub-document and array members
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_enum_mix", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"v": {"enum": [1, "two", true, null, {"x": 1}, [1, 2]]}}}}}');
RESET client_min_messages;
-- bool true -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"1", "v":true}]}');
-- bool false (not in enum) -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"2", "v":false}]}');
-- sub-document deep equality match -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"3", "v":{"x":1}}]}');
-- sub-document deep equality miss -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"4", "v":{"x":2}}]}');
-- array deep equality match -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"5", "v":[1, 2]}]}');
-- string match -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"6", "v":"two"}]}');
-- explicit null (null in enum) -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_mix", "documents":[{"_id":"7", "v":null}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_enum_mix') ORDER BY shard_key_value, object_id;

---------------------------------------------enum combined with bsonType---------------------------------------
-- both bsonType and enum constraints must be satisfied
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_enum_type", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"v": {"bsonType": "int", "enum": [1, 2, 3]}}}}}');
RESET client_min_messages;
-- int 2: both satisfied -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_type", "documents":[{"_id":"1", "v":2}]}');
-- double 2.0: enum cross-type matches but bsonType int fails -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_type", "documents":[{"_id":"2", "v":{"$numberDouble":"2.0"}}]}');
-- int 5: bsonType ok but not in enum -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_type", "documents":[{"_id":"3", "v":5}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_enum_type') ORDER BY shard_key_value, object_id;

---------------------------------------------enum on a nested property-----------------------------------------
-- enum applied to a property inside a nested object
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_enum_nested", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"a": {"bsonType": "object", "properties": {"b": {"enum": ["x", "y"]}}}}}}}');
RESET client_min_messages;
-- nested a.b in enum -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_nested", "documents":[{"_id":"1", "a":{"b":"x"}}]}');
-- nested a.b not in enum -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_enum_nested", "documents":[{"_id":"2", "a":{"b":"z"}}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_enum_nested') ORDER BY shard_key_value, object_id;

---------------------------------------------oneOf keyword------------------------------------------------------
-- Top-level oneOf with two disjoint sub-schemas; a document must match exactly one.
-- A: object with required "a" of type int
-- B: object with required "b" of type string
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_oneof", "validator": {"$jsonSchema": {"oneOf": [ {"bsonType": "object", "required": ["a"], "properties": {"a": {"bsonType": "int"}}}, {"bsonType": "object", "required": ["b"], "properties": {"b": {"bsonType": "string"}}} ]}}}');
RESET client_min_messages;
-- matches only sub-schema A -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof", "documents":[{"_id":"1", "a":1}]}');
-- matches only sub-schema B -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof", "documents":[{"_id":"2", "b":"hello"}]}');
-- matches both sub-schemas -> fail (oneOf requires exactly one match)
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof", "documents":[{"_id":"3", "a":1, "b":"hello"}]}');
-- matches neither: "a" has wrong type and "b" is absent -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof", "documents":[{"_id":"4", "a":"not-int"}]}');
-- matches neither: no relevant fields present -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof", "documents":[{"_id":"5", "c":1}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_oneof') ORDER BY shard_key_value, object_id;

-- Field-level oneOf: property "v" must match exactly one of {int, string}.
-- This exercises the property-recursion validation path, which is distinct from the top-level oneOf path above.
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_oneof_field", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"v": {"oneOf": [ {"bsonType": "int"}, {"bsonType": "string"} ]}}}}}');
RESET client_min_messages;
-- v is int -> matches only the int sub-schema -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_field", "documents":[{"_id":"1", "v":1}]}');
-- v is string -> matches only the string sub-schema -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_field", "documents":[{"_id":"2", "v":"hello"}]}');
-- v is double -> matches neither int nor string -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_field", "documents":[{"_id":"3", "v":1.5}]}');
-- v is bool -> matches neither int nor string -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_field", "documents":[{"_id":"4", "v":true}]}');
-- v absent -> the property schema is not evaluated -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_field", "documents":[{"_id":"5", "w":1}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_oneof_field') ORDER BY shard_key_value, object_id;

-- oneOf combined with a sibling keyword (properties) at the same level; both constraints must hold (AND).
-- oneOf requires exactly one of {has "a", has "b"}; the sibling properties requires "n" to be int when present.
SET client_min_messages TO WARNING;
SELECT documentdb_api.create_collection_view('schema_validation_insertion', '{ "create": "col_oneof_and", "validator": {"$jsonSchema": {"bsonType": "object", "properties": {"n": {"bsonType": "int"}}, "oneOf": [ {"required": ["a"]}, {"required": ["b"]} ]}}}');
RESET client_min_messages;
-- sibling properties holds (n is int) AND oneOf holds (only "a") -> succeed
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_and", "documents":[{"_id":"1", "n":1, "a":1}]}');
-- oneOf holds (only "a") but sibling properties fails (n is string) -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_and", "documents":[{"_id":"2", "n":"x", "a":1}]}');
-- sibling properties holds (n is int) but oneOf fails (matches both "a" and "b") -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_and", "documents":[{"_id":"3", "n":1, "a":1, "b":2}]}');
-- sibling properties holds (n is int) but oneOf fails (matches neither "a" nor "b") -> fail
SELECT documentdb_api.insert('schema_validation_insertion', '{"insert":"col_oneof_and", "documents":[{"_id":"4", "n":1, "c":1}]}');
SELECT shard_key_value, object_id, document from documentdb_api.collection('schema_validation_insertion','col_oneof_and') ORDER BY shard_key_value, object_id;