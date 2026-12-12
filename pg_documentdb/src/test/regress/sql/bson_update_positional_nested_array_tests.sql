-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;
SET documentdb.next_collection_id TO 4300;
SET documentdb.next_collection_index_id TO 4300;

-- When the query filter traverses more than one array level (e.g. outer.inner.item.id),
-- the positional $ must resolve to the index of the matching element in the
-- outermost array, not the index matched in an inner array.

-- (a) plain positional $: matches at outer[0]/inner[0], outer[1]/inner[0] and outer[0]/inner[1]
SELECT documentdb_api.insert_one('pos_nested_db', 'plain', '{ "_id": 1, "outer": [ { "inner": [ { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'plain', '{ "_id": 2, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 } ] }, { "inner": [ { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'plain', '{ "_id": 3, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 }, { "item": { "id": 1 }, "q": 1 } ] } ] }');

SELECT documentdb_api.update('pos_nested_db', '{ "update": "plain", "updates": [ { "q": { "outer.inner.item.id": 1 }, "u": { "$set": { "outer.$.hit": true } }, "multi": true } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'plain') ORDER BY object_id;

-- (b) positional $ combined with a filtered identifier $[e]
SELECT documentdb_api.insert_one('pos_nested_db', 'filtered', '{ "_id": 1, "outer": [ { "inner": [ { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'filtered', '{ "_id": 2, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 } ] }, { "inner": [ { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'filtered', '{ "_id": 3, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 }, { "item": { "id": 1 }, "q": 1 } ] } ] }');

SELECT documentdb_api.update('pos_nested_db', '{ "update": "filtered", "updates": [ { "q": { "outer.inner.item.id": 1 }, "u": { "$mul": { "outer.$.inner.$[e].q": 100 } }, "multi": true, "arrayFilters": [ { "e.item.id": 1 } ] } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'filtered') ORDER BY object_id;

-- updateOne and findAndModify resolve $ the same way
SELECT documentdb_api.insert_one('pos_nested_db', 'single', '{ "_id": 2, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 } ] }, { "inner": [ { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'single', '{ "_id": 3, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 }, { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "single", "updates": [ { "q": { "_id": 2, "outer.inner.item.id": 1 }, "u": { "$set": { "outer.$.hit": true } }, "multi": false } ] }');
SELECT documentdb_api.find_and_modify('pos_nested_db', '{ "findAndModify": "single", "query": { "_id": 3, "outer.inner.item.id": 1 }, "update": { "$set": { "outer.$.hit": true } }, "new": true }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'single') ORDER BY object_id;

-- the positional projection uses the same index
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('pos_nested_db', '{ "find": "single", "filter": { "outer.inner.item.id": 1 }, "projection": { "outer.$": 1 }, "sort": { "_id": 1 } }');

-- $elemMatch on the outer array, and $elemMatch on the inner array reached through the outer array
SELECT documentdb_api.insert_one('pos_nested_db', 'elemmatch', '{ "_id": 1, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 } ] }, { "inner": [ { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'elemmatch', '{ "_id": 2, "outer": [ { "inner": [ { "item": { "id": 9 }, "q": 1 }, { "item": { "id": 1 }, "q": 1 } ] } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "elemmatch", "updates": [ { "q": { "outer": { "$elemMatch": { "inner.item.id": 1 } } }, "u": { "$set": { "outer.$.outerMatch": true } }, "multi": true } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "elemmatch", "updates": [ { "q": { "outer.inner": { "$elemMatch": { "item.id": 1 } } }, "u": { "$set": { "outer.$.innerMatch": true } }, "multi": true } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'elemmatch') ORDER BY object_id;

-- a scalar array as the leaf under an outer array
SELECT documentdb_api.insert_one('pos_nested_db', 'leafarray', '{ "_id": 1, "a": [ { "v": [ 5, 6 ] }, { "v": [ 7, 8, 9 ] } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "leafarray", "updates": [ { "q": { "a.v": 9 }, "u": { "$set": { "a.$.hit": true } } } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'leafarray') ORDER BY object_id;

-- three array levels: the outermost index wins
SELECT documentdb_api.insert_one('pos_nested_db', 'threelevels', '{ "_id": 1, "x": [ { "y": [ { "z": [ { "k": 0 } ] } ] }, { "y": [ { "z": [ { "k": 0 } ] }, { "z": [ { "k": 0 }, { "k": 0 }, { "k": 1 } ] } ] } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "threelevels", "updates": [ { "q": { "x.y.z.k": 1 }, "u": { "$set": { "x.$.hit": true } } } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'threelevels') ORDER BY object_id;

-- a single array level is unchanged
SELECT documentdb_api.insert_one('pos_nested_db', 'onelevel', '{ "_id": 1, "a": [ { "b": 1 }, { "b": 2 }, { "b": 3 } ] }');
SELECT documentdb_api.insert_one('pos_nested_db', 'onelevel', '{ "_id": 2, "a": [ 4, 5, 6 ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "onelevel", "updates": [ { "q": { "_id": 1, "a.b": 3 }, "u": { "$set": { "a.$.hit": true } } } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "onelevel", "updates": [ { "q": { "_id": 2, "a": 5 }, "u": { "$set": { "a.$": 50 } } } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'onelevel') ORDER BY object_id;

-- an explicit array index in the path keeps resolving $ against the array traversed after it
SELECT documentdb_api.insert_one('pos_nested_db', 'explicitindex', '{ "_id": 1, "outer": [ { "inner": [ { "id": 9 }, { "id": 1 } ] } ] }');
SELECT documentdb_api.update('pos_nested_db', '{ "update": "explicitindex", "updates": [ { "q": { "outer.0.inner.id": 1 }, "u": { "$set": { "outer.0.inner.$.hit": true } } } ] }');
SELECT document FROM documentdb_api.collection('pos_nested_db', 'explicitindex') ORDER BY object_id;
