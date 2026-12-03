# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.
#
# Base backups require a replication connection, unavailable to SQL/isolation sessions.

use strict;
use warnings;
use IPC::Run qw(start);
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('currentop_basebackup');
$node->init(allows_streaming => 1);
$node->append_conf('postgresql.conf', q{
shared_preload_libraries = 'pg_cron,pg_documentdb_core,pg_documentdb,pg_documentdb_extended_rum'
cron.database_name = 'postgres'
documentdb.rum_library_load_option = 'require_documentdb_extended_rum'
documentdb.enableBackgroundWorker = off
documentdb.enableBackgroundWorkerJobs = off
});
$node->start;
$node->safe_psql('postgres', q{
CREATE EXTENSION documentdb_core CASCADE;
CREATE EXTENSION documentdb CASCADE;
});

my $current_op = q{
SELECT document
FROM documentdb_api_internal.current_op_aggregation(
    '{"allUsers":true,"localOps":true}')
WHERE document OPERATOR(documentdb_api_catalog.@@)
    '{"op":"basebackup"}'
};
is($node->safe_psql('postgres', "SELECT count(*) FROM ($current_op) activities"),
    '0', 'no basebackup activity without a backup');

my ($stdout, $stderr) = ('', '');
my $backup = start(
    ['pg_basebackup', '--dbname=' . $node->connstr('postgres'),
     '--pgdata=' . $node->backup_dir . '/currentop',
     '--checkpoint=fast', '--max-rate=32', '--wal-method=none', '--no-sync'],
    '>', \$stdout, '2>', \$stderr);

$node->poll_query_until('postgres', q{
SELECT EXISTS (
    SELECT 1 FROM pg_catalog.pg_stat_progress_basebackup
    WHERE backup_streamed > 0 AND backup_total > 0);
}) or BAIL_OUT("base backup did not start streaming: $stderr");

is($node->safe_psql('postgres', qq{
SET documentdb.current_op_application_name = 'unrelated_client';
SELECT count(*) FROM ($current_op) activities
WHERE document OPERATOR(documentdb_api_catalog.@@) '{
    "active":true,
    "basebackup.phase":{"\$type":"string"},
    "basebackup.backup_total":{"\$type":"long","\$gt":0},
    "basebackup.backup_streamed":{"\$type":"long","\$gt":0},
    "pid":{"\$exists":false},
    "opid":{"\$exists":false},
    "op_prefix":{"\$exists":false}
}';
}), '1', 'basebackup includes typed progress and no PID-derived identity despite application filtering');

isnt($node->safe_psql('postgres', q{
SELECT document
FROM documentdb_api_catalog.bson_aggregation_pipeline('admin', '{
    "aggregate":1,
    "pipeline":[
        {"$currentOp":{"allUsers":true}},
        {"$match":{"op":"basebackup","basebackup.phase":{"$exists":true}}}
    ]
}');
}), '',
    'basebackup survives worker result merging in the currentOp pipeline');

$backup->signal('INT');
$backup->finish;
$node->poll_query_until('postgres',
    'SELECT count(*) = 0 FROM pg_catalog.pg_stat_progress_basebackup')
    or BAIL_OUT('base backup did not stop');
is($node->safe_psql('postgres', "SELECT count(*) FROM ($current_op) activities"),
    '0', 'basebackup activity disappears when the backup stops');

$node->stop;
done_testing();
