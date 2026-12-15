// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

const target = db.getSiblingDB("usage_insights_smoke_canary");
target.records.insertOne({ n: 1 });
target.records.findOne({ n: 1 });
let observedError = false;
try {
    const result = target.runCommand({ unsupported_insights_smoke: 1 });
    observedError = result.ok === 0;
} catch (error) {
    observedError = Number.isInteger(error.code);
}
if (!observedError) {
    quit(2);
}
print("command smoke exercised");