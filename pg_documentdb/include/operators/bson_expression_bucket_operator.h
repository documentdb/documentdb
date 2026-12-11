/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/operators/bson_expression_bucket_operator.h
 *
 * Common function declarations for method used for $bucket aggregation stage
 *
 *-------------------------------------------------------------------------
 */

#ifndef BSON_EXPRESSION_BUCKET_OPERATOR_H
#define BSON_EXPRESSION_BUCKET_OPERATOR_H

#include "io/bson_core.h"

void RewriteBucketGroupSpec(const bson_value_t *bucketSpec, bson_value_t *groupSpec);

#endif
