-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 27130000;
SET documentdb.next_collection_index_id TO 27130000;

-- In a find projection, $meta is neither an inclusion nor an exclusion.
SELECT documentdb_api.create_collection('find_meta_db', 'articles');

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'find_meta_db',
    '{ "createIndexes": "articles", "indexes": [ { "key": { "subject": "text" }, "name": "subject_text" } ] }',
    TRUE);

SELECT documentdb_api.insert_one('find_meta_db', 'articles', '{ "_id": 1, "subject": "coffee", "author": "xyz", "views": 50 }');
SELECT documentdb_api.insert_one('find_meta_db', 'articles', '{ "_id": 2, "subject": "Baking a cake", "author": "abc", "views": 90, "tags": [1, 2, 3], "other": [5, 6, 7] }');

-- $meta alone projects the whole document
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "score": { "$meta": "textScore" } } }');

-- $meta with an exclusion is an exclusion projection
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "views": 0, "score": { "$meta": "textScore" } } }');
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "score": { "$meta": "textScore" }, "views": 0 } }');

-- $meta with an inclusion is an inclusion projection
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "author": 1, "score": { "$meta": "textScore" } } }');
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "score": { "$meta": "textScore" }, "author": 1 } }');

-- $meta with _id excluded only
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "_id": 0, "score": { "$meta": "textScore" } } }');

-- $meta on a nested path
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "meta.score": { "$meta": "textScore" } } }');
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "meta": { "score": { "$meta": "textScore" } } } }');

-- $meta next to $slice is an exclusion projection
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "tags": { "$slice": 1 }, "score": { "$meta": "textScore" } } }');

-- $meta next to $elemMatch is an inclusion projection, whatever the order
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "tags": { "$elemMatch": { "$gt": 1 } }, "score": { "$meta": "textScore" } } }');
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "score": { "$meta": "textScore" }, "tags": { "$elemMatch": { "$gt": 1 } } } }');

-- $slice wins over $elemMatch
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "tags": { "$slice": 1 }, "other": { "$elemMatch": { "$gt": 5 } }, "score": { "$meta": "textScore" } } }');

-- $meta alone with a sort on the text score
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "coffee cake" } }, "projection": { "score": { "$meta": "textScore" } }, "sort": { "score": { "$meta": "textScore" }, "_id": 1 } }');

-- inclusion and exclusion together are still rejected
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "$text": { "$search": "cake" } }, "projection": { "author": 1, "views": 0, "score": { "$meta": "textScore" } } }');

-- other expressions still count as an inclusion
SELECT document FROM bson_aggregation_find('find_meta_db',
    '{ "find": "articles", "filter": { "_id": 2 }, "projection": { "upper": { "$toUpper": "$author" } } }');

-- $project in an aggregation is unchanged: $meta alone keeps only _id and the score
SELECT document FROM bson_aggregation_pipeline('find_meta_db',
    '{ "aggregate": "articles", "pipeline": [ { "$match": { "$text": { "$search": "cake" } } }, { "$project": { "score": { "$meta": "textScore" } } } ] }');

SELECT documentdb_api.drop_collection('find_meta_db', 'articles');
