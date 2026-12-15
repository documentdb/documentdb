# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

param([string]$Image = 'documentdb-local:bundled-telemetry-review')

$ErrorActionPreference = 'Stop'
$name = 'usage-bundled-smoke-' + [Guid]::NewGuid().ToString('N').Substring(0, 8)
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../../..')).Path
$python = '/home/documentdb/gateway/telemetry/venv/bin/python3'
$script = '/workspace/oss/documentdb-local/telemetry/tests/smoke_receiver.py'
$output = Join-Path ([System.IO.Path]::GetTempPath()) ($name + '.out')
$errors = Join-Path ([System.IO.Path]::GetTempPath()) ($name + '.err')
$oldPassword = $env:PASSWORD
$capture = $null
try {
    $env:PASSWORD = [Guid]::NewGuid().ToString('N') + [Guid]::NewGuid().ToString('N')
    docker run --detach --pull never --network none --name $name `
        --env USERNAME=insights_smoke_user --env PASSWORD --env INIT_DATA=false `
        --env DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT=http://127.0.0.1:4318/telemetry `
        --env DOCUMENTDB_ERROR_TELEMETRY_INTERVAL_S=60 `
        --mount "type=bind,source=$root,target=/workspace,readonly" $Image
    if ($LASTEXITCODE -ne 0) { throw 'Single-container smoke did not start' }
    $capture = Start-Process docker -ArgumentList @('exec', $name, $python, '-B', $script) `
        -NoNewWindow -PassThru -RedirectStandardOutput $output -RedirectStandardError $errors
    $null = $capture.Handle
    docker exec $name bash -c 'for attempt in {1..600}; do if documentdb-healthcheck >/dev/null 2>&1 && curl --fail --silent http://127.0.0.1:4318/ready >/dev/null; then exit 0; fi; sleep 0.25; done; exit 1'
    if ($LASTEXITCODE -ne 0) { throw 'Database or loopback capture did not become ready' }
    docker exec $name bash -c 'mongosh --host 127.0.0.1 --port 10260 --tls --tlsAllowInvalidCertificates --username "$USERNAME" --password "$PASSWORD" --quiet --file /workspace/oss/documentdb-local/telemetry/tests/commands.js'
    if ($LASTEXITCODE -ne 0) { throw 'Successful and failed wire-command smoke failed' }
    docker exec $name bash -c 'mongosh --host 127.0.0.1 --port 10260 --tls --tlsAllowInvalidCertificates --username "$USERNAME" --password invalid_smoke_password --quiet --eval quit >/dev/null 2>&1; test $? -ne 0'
    if ($LASTEXITCODE -ne 0) { throw 'Failed-login smoke unexpectedly succeeded' }
    if (-not $capture.WaitForExit(300000)) { throw 'Bundled summaries did not arrive within the smoke deadline' }
    $capture.WaitForExit()
    $receipt = Get-Content $output -Raw
    if ($capture.ExitCode -ne 0 -or $receipt -notmatch '"smoke": "passed"') {
        Write-Output $receipt
        Get-Content $errors
        throw 'Bundled OTLP summary validation failed'
    }
    Write-Output $receipt
    'pid=$(pgrep -f "^/home/documentdb/gateway/telemetry/venv/bin/python3 -B /home/documentdb/gateway/telemetry/receiver.py$"); test -n "$pid" && kill -KILL "$pid" && documentdb-healthcheck' | docker exec --interactive $name bash -c "tr -d '\r' | bash"
    if ($LASTEXITCODE -ne 0) { throw 'Collector failure affected database health' }
    Write-Output 'Collector failure leaves database healthy'
    docker stop --time 30 $name
    if ($LASTEXITCODE -ne 0) { throw 'Database shutdown failed after collector failure' }
    docker rm --volumes $name
    if ($LASTEXITCODE -ne 0) { throw 'Smoke container cleanup failed' }

    $cases = @(
        @('--env', 'DOCUMENTDB_ERROR_TELEMETRY=false'),
        @('--env', 'DOCUMENTDB_USAGE_TELEMETRY=false'),
        @('--env', 'NO_ANALYTICS=1'),
        @('--env', 'DO_NOT_TRACK=1'),
        @('--env', 'CI=true'),
        @('--env', 'DOCUMENTDB_ERROR_TELEMETRY='),
        @('--env', 'DOCUMENTDB_ERROR_TELEMETRY=invalid'),
        @('--env', 'ENABLE_TELEMETRY=true'),
        @('--cli', '--disable-usage-telemetry')
    )
    foreach ($case in $cases) {
        $arguments = @('run', '--detach', '--pull', 'never', '--network', 'none', '--name', $name,
            '--env', 'USERNAME=insights_smoke_user', '--env', 'PASSWORD', '--env', 'INIT_DATA=false',
            '--env', 'DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT=http://127.0.0.1:4318/telemetry')
        if ($case[0] -eq '--cli') { $arguments += @($Image, $case[1]) }
        else { $arguments += $case + @($Image) }
        docker @arguments
        if ($LASTEXITCODE -ne 0) { throw "Opt-out container did not start: $($case[1])" }
        docker exec $name bash -c 'for attempt in {1..600}; do if documentdb-healthcheck >/dev/null 2>&1; then exit 0; fi; sleep 0.25; done; exit 1'
        if ($LASTEXITCODE -ne 0) { throw "Opt-out affected database startup: $($case[1])" }
        'jq -e ".active == false" /run/documentdb-usage/source.json >/dev/null && ! pgrep -f "^/home/documentdb/gateway/telemetry/venv/bin/python3 -B /home/documentdb/gateway/telemetry/receiver.py$"' | docker exec --interactive $name bash -c "tr -d '\r' | bash"
        if ($LASTEXITCODE -ne 0) { throw "Opt-out did not suppress bundled collector: $($case[1])" }
        docker stop --time 30 $name
        if ($LASTEXITCODE -ne 0) { throw 'Opt-out container shutdown failed' }
        $exitCode = docker inspect --format '{{.State.ExitCode}}' $name
        if ($LASTEXITCODE -ne 0 -or $exitCode.Trim() -ne '0') { throw 'Opt-out container did not exit cleanly' }
        docker rm --volumes $name
        if ($LASTEXITCODE -ne 0) { throw 'Opt-out container cleanup failed' }
        Write-Output "Verified no collector and clean shutdown: $($case[1])"
    }
} finally {
    if ($capture -and -not $capture.HasExited) { $capture.Kill() }
    $remaining = docker ps --all --quiet --filter "name=^/$name`$"
    if ($remaining) {
        docker stop --time 30 $name
        docker rm --force --volumes $name
    }
    Remove-Item $output, $errors -ErrorAction SilentlyContinue
    $env:PASSWORD = $oldPassword
}