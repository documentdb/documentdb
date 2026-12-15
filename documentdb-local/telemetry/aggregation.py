# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Bounded, identity-free summaries of sanitized, single-gateway DELTA metrics.

The receiver must enforce DELTA temporality and strip resource/namespace attributes.
Only operation error.type is a failure signal; embedded write errors are not visible
here. Authentication outcomes are separate and do not identify credential errors.
No input dictionaries, raw names, error strings, or source timestamps survive ingest.
Only canonical allowlisted error names survive in fixed counters.

Replay suppression hashes each whole normalized batch, after summing namespace
series. It survives drain, but is limited to 1024 batches and 300 monotonic seconds.
Identical sanitized batches from different sources collide intentionally; splitting
or combining batches defeats suppression. This is not durable exactly-once delivery.
Snapshots are ordinary, detached dictionaries for JSON/query-string serialization;
the aggregator never changes them after returning them.
"""

from collections import OrderedDict
import hashlib
import json
import threading
import time
from types import MappingProxyType

# Fixed named-error pairs verified against the OSS gateway's generated
# all_error_mappings_oss_generated.csv. Opaque Location entries are excluded,
# keeping the vocabulary below 256 counters including UnknownError. No runtime
# source-file access, SQL-state parsing or exception-message classification.
ERROR_CODES = MappingProxyType({
    "InternalError": 1,
    "BadValue": 2,
    "GraphContainsCycle": 5,
    "HostUnreachable": 6,
    "FailedToParse": 9,
    "UserNotFound": 11,
    "Unauthorized": 13,
    "TypeMismatch": 14,
    "Overflow": 15,
    "InvalidLength": 16,
    "AuthenticationFailed": 18,
    "IllegalOperation": 20,
    "InvalidBSON": 22,
    "AlreadyInitialized": 23,
    "LockTimeout": 24,
    "NamespaceNotFound": 26,
    "IndexNotFound": 27,
    "PathNotViable": 28,
    "RoleNotFound": 31,
    "CannotBackfillArray": 34,
    "ConflictingUpdateOperators": 40,
    "CursorNotFound": 43,
    "NamespaceExists": 48,
    "ExceededTimeLimit": 50,
    "DollarPrefixedFieldName": 52,
    "CanNotBeTypeArray": 53,
    "NotSingleValueField": 54,
    "EmptyFieldName": 56,
    "DottedFieldName": 57,
    "CommandNotFound": 59,
    "ShardKeyNotFound": 61,
    "ImmutableField": 66,
    "CannotCreateIndex": 67,
    "IndexAlreadyExists": 68,
    "InvalidOptions": 72,
    "InvalidNamespace": 73,
    "IndexOptionsConflict": 85,
    "IndexKeySpecsConflict": 86,
    "ShutdownInProgress": 91,
    "NotExactValueField": 111,
    "WriteConflict": 112,
    "CommandNotSupported": 115,
    "ConflictingOperationInProgress": 117,
    "NamespaceNotSharded": 118,
    "DocumentFailedValidation": 121,
    "FailedToSatisfyReadPreference": 133,
    "CursorInUse": 143,
    "ExceededMemoryLimit": 146,
    "DurationOverflow": 159,
    "ViewDepthLimitExceeded": 165,
    "CommandNotSupportedOnView": 166,
    "OptionNotSupportedOnView": 167,
    "CannotIndexParallelArrays": 171,
    "QueryPlanKilled": 176,
    "AmbiguousIndexKeyPattern": 181,
    "ClientMetadataCannotBeMutated": 186,
    "InvalidIndexSpecificationOption": 197,
    "CannotBuildIndexKeys": 201,
    "QueryFeatureNotAllowed": 224,
    "TransactionTooOld": 225,
    "MaxSubPipelineDepthExceeded": 232,
    "ConversionFailure": 241,
    "NoSuchTransaction": 251,
    "TransactionCommitted": 256,
    "TooManyLogicalSessions": 261,
    "OperationNotSupportedInTransaction": 263,
    "IndexBuildAborted": 276,
    "UnableToFindIndex": 291,
    "CollectionUUIDMismatch": 361,
    "ReauthenticationRequired": 391,
    "InvalidPassword": 392,
    "UserCountLimitExceeded": 8000,
    "NotWritablePrimary": 10107,
    "BsonObjectTooLarge": 10334,
    "DuplicateKey": 11000,
    "BackgroundOperationInProgressForNamespace": 12587,
    "MergeStageNoMatchingDocument": 13113,
    "DbAlreadyExists": 13297,
    "OutOfDiskSpace": 14031,
    "DollarAddNumericOrDateTypes": 16554,
    "DollarModByZeroProhibited": 16610,
    "DollarModOnlyNumeric": 16611,
    "DollarAddOnlyOneDate": 16612,
    "HashedIndexDoNotSupportArrayValues": 16766,
    "DollarCondMissingIfParameter": 17080,
    "DollarCondMissingThenParameter": 17081,
    "DollarCondMissingElseParameter": 17082,
    "DollarCondBadParameter": 17083,
    "DollarSizeRequiresArray": 17124,
    "ExactlyOneTextIndex": 17194,
    "DocumentAfterUpdateLargerThanMaxSize": 17419,
    "DocumentToUpsertLargerThanMaxSize": 17420,
    "RangeArgumentExpressionArgsOutOfRange": 28667,
    "DollarAbsCantTakeLongMinValue": 28680,
    "ArrayOperatorElemAtFirstArgMustBeArray": 28689,
    "DollarArrayElemAtSecondArgArgMustBeNumeric": 28690,
    "DollarArrayElemAtSecondArgArgMustBe32Bit": 28691,
    "DollarSqrtGreaterOrEqualToZero": 28714,
    "DollarSliceInvalidInput": 28724,
    "DollarSliceInvalidTypeSecondArg": 28725,
    "DollarSliceInvalidValueSecondArg": 28726,
    "DollarSliceInvalidTypeThirdArg": 28727,
    "DollarSliceInvalidValueThirdArg": 28728,
    "DollarSliceInvalidSignThirdArg": 28729,
    "DollarLogArgumentMustBeNumeric": 28756,
    "DollarLogBaseMustBeNumeric": 28757,
    "DollarLogNumberMustBePositive": 28758,
    "DollarLogBaseMustBeGreaterThanOne": 28759,
    "DollarLog10MustBePositiveNumber": 28761,
    "DollarPowBaseMustBeNumeric": 28762,
    "DollarPowExponentMustBeNumeric": 28763,
    "DollarPowExponentInvalidForZeroBase": 28764,
    "DollarLnMustBePositiveNumber": 28766,
    "KeyCannotContainNullByte": 31032,
    "DollarSwitchRequiresObject": 40060,
    "DollarSwitchRequiresArrayForBranches": 40061,
    "DollarSwitchRequiresObjectForEachBranch": 40062,
    "DollarSwitchUnknownArgumentForBranch": 40063,
    "DollarSwitchRequiresCaseExpressionForBranch": 40064,
    "DollarSwitchRequiresThenExpressionForBranch": 40065,
    "DollarSwitchNoMatchingBranchAndNoDefault": 40066,
    "DollarSwitchBadArgument": 40067,
    "DollarSwitchRequiresAtLeastOneBranch": 40068,
    "DollarInRequiresArray": 40081,
    "UnrecognizedCommand": 40324,
    "DollarArrayToObjectRequiresArray": 40386,
    "DollarObjectToArrayRequiresObject": 40390,
    "DollarArrayToObjectAllMustBeObjects": 40391,
    "DollarArrayToObjectIncorrectNumberOfKeys": 40392,
    "DollarArrayToObjectRequiresObjectWithKAndV": 40393,
    "DollarArrayToObjectObjectKeyMustBeString": 40394,
    "DollarArrayToObjectArrayKeyMustBeString": 40395,
    "DollarArrayToObjectAllMustBeArrays": 40396,
    "DollarArrayToObjectIncorrectArrayLength": 40397,
    "DollarArrayToObjectBadInputTypeFormat": 40398,
    "DollarMergeObjectsInvalidType": 40400,
    "UnknownBsonField": 40415,
    "ChangeStreamBadResumeToken": 40647,
    "InsufficientPrivilege": 42501,
    "NotARetryableWriteCommand": 50768,
    "DollarRoundOverflowInt64": 51080,
    "DollarRoundFirstArgMustBeNumeric": 51081,
    "DollarRoundPrecisionMustBeIntegral": 51082,
    "DollarRoundPrecisionOutOfRange": 51083,
    "DollarIfNullRequiresAtLeastTwoArgs": 1257300,
    "DollarRandNonEmptyArgument": 3040501,
    "IntermediateResultTooLarge": 4031700,
    "DollarSetFieldRequiresObject": 4161100,
    "DollarSetFieldUnknownArgument": 4161101,
})
UNKNOWN_ERROR = "UnknownError"
ERROR_TYPES = tuple(ERROR_CODES) + (UNKNOWN_ERROR,)
ERROR_NAMES = MappingProxyType({
    spelling: name
    for name, code in ERROR_CODES.items()
    for spelling in (name, str(code))
})


OPERATIONS_METRIC = "docdb.gateway.operations"
AUTHENTICATION_METRIC = "docdb.gateway.authentication.attempts"
MAX_COUNT = (1 << 63) - 1
MAX_BATCH_POINTS = 8192
MAX_RECENT_BATCHES = 1024
FRESHNESS_S = 300
FUTURE_S = 60
REPLAY_TTL_S = 300
OPERATIONS = (
    "find", "aggregate", "insert", "update", "delete", "get_more", "auth",
    "admin", "other",
)
ERROR_BUCKETS = (
    "authentication", "authorization", "invalid_request", "duplicate_key",
    "timeout", "unsupported", "internal", "other",
)

# RequestType Display uses PascalCase; also accept command spelling and families.
_OPERATION_NAMES = {
    "find": "find", "aggregate": "aggregate", "insert": "insert",
    "update": "update", "delete": "delete", "getmore": "get_more",
    "get_more": "get_more", "saslstart": "auth", "saslcontinue": "auth",
    "authenticate": "auth", "logout": "auth", "auth": "auth",
    "admin": "admin", "ping": "admin", "hello": "admin",
    "ismaster": "admin", "buildinfo": "admin", "serverstatus": "admin",
    "getparameter": "admin", "setparameter": "admin",
    "listdatabases": "admin", "listcollections": "admin",
    "listindexes": "admin", "create": "admin", "drop": "admin",
    "dropdatabase": "admin", "createindexes": "admin", "dropindexes": "admin",
}

# Categories for canonical names; all other allowlisted errors stay in "other".
# No message parsing, numeric ranges, or source/pool exception heuristics.
_ERROR_CATEGORIES = {
    "authentication": ("AuthenticationFailed", "InvalidPassword", "ReauthenticationRequired"),
    "authorization": ("Unauthorized", "InsufficientPrivilege"),
    "invalid_request": (
        "BadValue", "FailedToParse", "TypeMismatch", "InvalidLength",
        "InvalidOptions", "InvalidNamespace", "DocumentFailedValidation", "BsonObjectTooLarge",
    ),
    "duplicate_key": ("DuplicateKey",),
    "timeout": ("ExceededTimeLimit", "LockTimeout"),
    "unsupported": (
        "CommandNotFound", "CommandNotSupported", "CommandNotSupportedOnView",
        "OptionNotSupportedOnView", "QueryFeatureNotAllowed", "OperationNotSupportedInTransaction",
    ),
    "internal": ("InternalError",),
}
_CATEGORY_INDEX = {
    name: 1 + ERROR_BUCKETS.index(bucket)
    for bucket, names in _ERROR_CATEGORIES.items()
    for name in names
}
_ERROR_INDEX = {name: _CATEGORY_INDEX.get(name, 1 + ERROR_BUCKETS.index("other"))
                for name in ERROR_TYPES}


def _normalize(point, now_ns):
    """Return a fixed-vocabulary key and count, or None without retaining input."""
    if not isinstance(point, dict):
        return None
    metric = point.get("metric")
    if not isinstance(metric, str) or metric not in (
        OPERATIONS_METRIC, AUTHENTICATION_METRIC,
    ):
        return None
    value = point.get("value")
    start = point.get("start_ns")
    end = point.get("end_ns")
    if type(value) is not int or not 0 < value <= MAX_COUNT:
        return None
    if type(start) is not int or type(end) is not int:
        return None
    if not 0 < start <= end:
        return None
    if start < now_ns - FRESHNESS_S * 1_000_000_000:
        return None
    if end > now_ns + FUTURE_S * 1_000_000_000:
        return None
    outcome = point.get("outcome")
    if outcome is not None and (
        not isinstance(outcome, str) or outcome not in ("", "success", "failure")
    ):
        return None
    if metric == AUTHENTICATION_METRIC:
        if outcome not in ("success", "failure"):
            return None
        return (AUTHENTICATION_METRIC, "auth", outcome, start, end), value
    operation = point.get("operation")
    error = point.get("error_type")
    if not isinstance(operation, str) or (error is not None and not isinstance(error, str)):
        return None
    operation = _OPERATION_NAMES.get(operation.lower(), "other")
    error_name = "success" if error is None or error == "" else ERROR_NAMES.get(error, UNKNOWN_ERROR)
    return (OPERATIONS_METRIC, operation, error_name, start, end), value


class Aggregator:
    """Thread-safe, all-or-nothing counter updates with bounded replay memory.

    ingest returns counts of input points, not operation totals: accepted, rejected,
    duplicate. Overflow rejects the entire otherwise-valid batch without caching it.
    Points beyond MAX_BATCH_POINTS are rejected. Only receiver-sized finite batches
    should be passed. Window timing starts at construction/last drain, not at source
    timestamps; UTC start is rounded down to a minute and duration is monotonic.
    """

    def __init__(self, clock=time.monotonic, wall_clock=time.time):
        self._clock = clock
        self._wall_clock = wall_clock
        self._lock = threading.Lock()
        self._window_clock = clock()
        self._window_start = int(wall_clock() // 60) * 60
        self._operations = {operation: [0] * 9 for operation in OPERATIONS}
        self._authentication = [0, 0]
        self._errors = dict.fromkeys(ERROR_TYPES, 0)
        self._recent = OrderedDict()

    def ingest(self, points):
        """Normalize and sum series before hashing; serialize commit with drain."""
        canonical = {}
        accepted = rejected = 0
        now_ns = int(self._wall_clock() * 1_000_000_000)
        for index, point in enumerate(points):
            normalized = _normalize(point, now_ns) if index < MAX_BATCH_POINTS else None
            if normalized is None:
                rejected += 1
                continue
            key, value = normalized
            canonical[key] = canonical.get(key, 0) + value
            accepted += 1
        result = {"accepted": 0, "rejected": rejected, "duplicate": 0}
        if not canonical:
            return result
        # Values and keys are normalized before serialization; no raw identity is hashed.
        digest = hashlib.sha256(json.dumps(sorted(canonical.items())).encode("ascii")).digest()
        additions = {operation: [0] * 9 for operation in OPERATIONS}
        auth_additions = [0, 0]
        error_additions = dict.fromkeys(ERROR_TYPES, 0)
        for (metric, operation, error_name, _start, _end), value in canonical.items():
            if metric == AUTHENTICATION_METRIC:
                auth_additions[0 if error_name == "success" else 1] += value
            else:
                additions[operation][0 if error_name == "success" else _ERROR_INDEX[error_name]] += value
                if error_name != "success":
                    error_additions[error_name] += value
        with self._lock:
            now = self._clock()
            previous = self._recent.get(digest)
            if previous is not None and now - previous < REPLAY_TTL_S:
                result["duplicate"] = accepted
                return result
            # Bound the completion total, not just individual error buckets.
            overflow = any(
                sum(self._operations[operation]) + sum(values) > MAX_COUNT
                for operation, values in additions.items()
            ) or sum(self._authentication) + sum(auth_additions) > MAX_COUNT or any(
                self._errors[name] + value > MAX_COUNT for name, value in error_additions.items()
            )
            if overflow:
                result["rejected"] += accepted
                return result
            for operation, values in additions.items():
                self._operations[operation] = [
                    old + value for old, value in zip(self._operations[operation], values)
                ]
            self._authentication = [
                old + value for old, value in zip(self._authentication, auth_additions)
            ]
            for name, value in error_additions.items():
                self._errors[name] += value
            while self._recent:
                oldest = next(iter(self._recent))
                if now - self._recent[oldest] < REPLAY_TTL_S:
                    break
                self._recent.popitem(last=False)
            self._recent[digest] = now
            self._recent.move_to_end(digest)
            while len(self._recent) > MAX_RECENT_BATCHES:
                self._recent.popitem(last=False)
            result["accepted"] = accepted
        return result

    def drain(self):
        """Atomically snapshot/reset counters, retaining the replay cache.

        Every exported field is a string. No success claim is made for embedded
        write errors that did not set the operation metric's error.type attribute.
        """
        with self._lock:
            now = self._clock()
            base = {
                "schema_version": "otel_v2",
                "window_start": str(self._window_start),
                "window_duration_s": str(int(max(0, now - self._window_clock))),
            }
            summaries = []
            for operation, counts in self._operations.items():
                completed = sum(counts)
                if not completed:
                    continue
                summary = dict(base, event="documentdb_local_operation_summary", operation=operation)
                summary.update(completed_count=str(completed), failed_count=str(sum(counts[1:])))
                summary.update({
                    "error_" + bucket + "_count": str(value)
                    for bucket, value in zip(ERROR_BUCKETS, counts[1:])
                })
                summaries.append(summary)
            if any(self._authentication):
                summaries.append(dict(
                    base, event="documentdb_local_authentication_summary",
                    success_count=str(self._authentication[0]),
                    failed_count=str(self._authentication[1]),
                ))
            for name, count in self._errors.items():
                if count:
                    summaries.append(dict(
                        base, event="documentdb_local_error_summary",
                        error_type=name, error_count=str(count),
                    ))
            self._operations = {operation: [0] * 9 for operation in OPERATIONS}
            self._authentication = [0, 0]
            self._errors = dict.fromkeys(ERROR_TYPES, 0)
            self._window_clock = now
            self._window_start = int(self._wall_clock() // 60) * 60
            return summaries