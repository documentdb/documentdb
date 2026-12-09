# Rules to normalize test outputs. Our custom diff tool passes test output
# of tests through the substitution rules in this file before doing the
# actual comparison.
#
# An example of when this is useful is when an error happens on a different
# port number, or a different worker shard, or a different placement, etc.
# because we are running the tests in a different configuration.

# Ignore PostgreSQL catalog-cache diagnostics, including messages from included SQL.
/^(psql:[^:]+:[0-9]+: )?(s[0-9]+: )?DEBUG:  rehashing catalog cache id .*$/d

# PostgreSQL versions use different diagnostics for excessive tsquery operator depth.
s/^ERROR:  tsquery is too complex$/ERROR:  tsquery stack too small/

# Differing names can have differing table column widths
s/^-[+-]{2,}$/---------------------------------------------------------------------/g
s/^\s+/ /g
s/\s+$//g
s/Memory Usage: [0-9]+kB/Memory Usage: XXXkB/g
s/Memory: [0-9]+kB/Memory: XXXkB/g
s/Heap Blocks: exact=[0-9]+/Heap Blocks: exact=XXX/g
s/process [0-9]+ still waiting for ShareLock on transaction [0-9]+ after [0-9\.]+ ms/process XYZ still waiting on ShareLock on transaction T1 after D1 ms/g
s/process [0-9]+ acquired ShareLock on transaction [0-9]+ after [0-9\.]+ ms/process XYZ acquired ShareLock on transaction T1 after D1 ms/g
s/Distributed Subplan \d+/Distributed Subplan DDD/g
s/Distributed Subplan [0-9]+_[0-9]+/Distributed Subplan X_X/g
s/read_intermediate_result\('[0-9]+_[0-9]+'::text/read_intermediate_result\('X_X'::text/g
s/Type oid not supported \d+/Type oid not supported ddd/g
# Replace the values of the $$NOW time system variable with a constant
s/\"now\" : \{ \"\$date\" : \{ \"\$numberLong\" : \"[0-9]*\" \} \}/\"now\" : NOW_SYS_VARIABLE/g
s/\"sn\" : \{ \"\$date\" : \{ \"\$numberLong\" : \"[0-9]*\" \} \}/\"sn\" : NOW_SYS_VARIABLE/g
# Same as above but for BSON embedded in composite/record literals, where quotes are doubled
s/""now"" : \{ ""\$date"" : \{ ""\$numberLong"" : ""[0-9]*"" \} \}/""now"" : NOW_SYS_VARIABLE/g
s/""sn"" : \{ ""\$date"" : \{ ""\$numberLong"" : ""[0-9]*"" \} \}/""sn"" : NOW_SYS_VARIABLE/g
# Normalize only the BSON-encoded $$NOW date in update-worker dispatch notices.
/^NOTICE:  executing the command locally: SELECT .*\.update_worker\(/ s/(037661726961626c655370656300[0-9a-f]{8}096e6f7700)[0-9a-f]{16}/\10000000000000000/g
s/documentdb_api_catalog.shard_key_and_document/shard_key_and_document/g
s/documentdb_api_internal.generate_unique_shard_document/generate_unique_shard_document/g
s/documentdb_core.bson/bson/g
# Per-node commands can use any eligible collection relation as a transactional
# routing vehicle, so its DEBUG rows and error CONTEXT are not deterministic.
/^(s[0-9]+: )?DEBUG:  executing "WITH r1 AS \(SELECT dn.groupid AS groupid, MIN\(sh.logicalrelid::regclass::text\) FILTER /d
/^(s[0-9]+: )?DEBUG:  (Executing|Skipping) command_node_worker on table /d
/^CONTEXT:  SQL statement "SELECT .*command_node_worker/ s/(documentdb_data\.documents_)[0-9]+(_[0-9]+)?/\1<ROUTE_TABLE>/g
# The privilege-check wrapper adds an internal SPI frame to create-index errors.
/^(CONTEXT:  )?SQL statement "SELECT .*create_indexes_dispatch\(/d
/^(s[0-9]+: )?DEBUG:  executing "SELECT .*create_indexes_dispatch\(.*" via SPI$/d
# Dynamic cursor dispatch adds an internal SPI frame with a routing relation.
/^(CONTEXT:  )?SQL statement "SELECT .*cursor_dynamic_drain_page\(/d
# PostgreSQL versions can report collection ACL failures against either the
# coordinator table or its physical shard.
s/^(ERROR:  permission denied for table )documents_[0-9]+(_[0-9]+)?$/\1documents_<COLLECTION>/g
s/TTL job elapsed time: [+-]?[0-9]*\.?[0-9]+([eE][+-]?[0-9]+)?ms,/TTL job elapsed time:<redacted>/g
s/expiry_cutoff=[0-9]*,/expiry_cutoff=<redacted>/g
s/coord_binary_combine_agg/coord_combine_agg/g
s/worker_binary_partial_agg/worker_partial_agg/g
s/coord_combine_agg\('[0-9]+'/coord_combine_agg\('xxxx'/g
s/worker_partial_agg\('[0-9]+'/worker_partial_agg\('xxxx'/g
s/Node: host=localhost port=[0-9]+ dbname=[a-zA-Z]+/Node: host=localhost port=xxx dbname=yyy/g
s/Vacuum\[index=[0-9]+,vacuumCleanup=/Vacuum\[index=xxx,vacuumCleanup=/g
# Strip function OIDs (e.g. '12345'::oid) which shift when catalog objects are added/removed
# Must be after coord_combine_agg/worker_partial_agg rules to avoid conflicting replacements
s/'[0-9]+'::oid/'xxxx'::oid/g
