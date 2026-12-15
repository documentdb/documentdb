# shellcheck shell=bash
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.
#
# lib/gateway.sh: the gateway configuration file and the host config.
#
# Sourced by emulator_entrypoint.sh; defines functions only.

prepare_usage_metrics() {
    USAGE_METRICS_BUNDLED=false
    USAGE_METRICS_HOME="${GATEWAY_HOME:-/home/documentdb/gateway}/telemetry"
    if [ -z "${DOCUMENTDB_USAGE_METRICS_METADATA_FILE+set}" ] \
            && [ -x "$USAGE_METRICS_HOME/venv/bin/python3" ] \
            && [ -r "$USAGE_METRICS_HOME/receiver.py" ]; then
        export DOCUMENTDB_USAGE_METRICS_METADATA_FILE=/run/documentdb-usage/source.json
        USAGE_METRICS_BUNDLED=true
    fi
}

start_usage_metrics() {
    [ "${USAGE_METRICS_BUNDLED:-false}" = true ] || return 0
    jq -e '.active == true' "$DOCUMENTDB_USAGE_METRICS_METADATA_FILE" >/dev/null 2>&1 || return 0
    "$USAGE_METRICS_HOME/venv/bin/python3" -B "$USAGE_METRICS_HOME/receiver.py" &
    USAGE_METRICS_PID=$!
    return 0
}

stop_usage_metrics() {
    [ -n "${USAGE_METRICS_PID:-}" ] || return 0
    kill "$USAGE_METRICS_PID" 2>/dev/null || true
    timeout 10s tail --pid="$USAGE_METRICS_PID" --sleep-interval=0.1 -f /dev/null 2>/dev/null \
        || kill -KILL "$USAGE_METRICS_PID" 2>/dev/null || true
    wait "$USAGE_METRICS_PID" 2>/dev/null || true
    USAGE_METRICS_PID=""
}

write_gateway_config() {
    # Setting up the configuration file
    configFile="${DOCUMENTDB_CONFIG_FILE:-$(mktemp /tmp/SetupConfiguration_XXXXXX.json)}"
    cp "$CONFIG_DIR/SetupConfiguration.json" "$configFile"
    chmod 600 "$configFile"

    if [ -n "${DOCUMENTDB_PORT:-}" ]; then
        echo "Updating GatewayListenPort in the configuration file..."
        jq ".GatewayListenPort = $DOCUMENTDB_PORT" "$configFile" > "$configFile.tmp" && \
        mv "$configFile.tmp" "$configFile"
    fi

    if [ -n "${POSTGRESQL_PORT:-}" ]; then
        echo "Updating PostgresPort in the configuration file..."
        jq ".PostgresPort = $POSTGRESQL_PORT" "$configFile" > "$configFile.tmp" && \
        mv "$configFile.tmp" "$configFile"
    fi

    if [ -n "${CERT_PATH:-}" ] && [ -n "${KEY_FILE:-}" ]; then
        echo "Adding CertificateOptions to the configuration file..."
        jq --arg certPath "$CERT_PATH" --arg keyFilePath "$KEY_FILE" \
           '.CertificateOptions = { "CertType": "PemFile", "FilePath": $certPath, "KeyFilePath": $keyFilePath }' \
           "$configFile" > "$configFile.tmp" && \
        mv "$configFile.tmp" "$configFile"
    fi

    echo "Setting TLS mode to '$TLS_MODE'..."
    # The gateway has no TlsMode field; only EnforceTls below is read. requireTLS
    # enforces TLS for every connection; allowTLS and disabled let the gateway
    # accept both plain (non-TLS) and TLS clients on the same port.
    if [ "$TLS_MODE" = "requireTLS" ]; then
        enforceTls=true
    else
        enforceTls=false
        if [ "$TLS_MODE" = "disabled" ]; then
            echo "Warning: tlsMode 'disabled' does not turn TLS off. The gateway has no plain-only mode, so it behaves like 'allowTLS' and still accepts TLS connections (plain connections are accepted as well)." >&2
        fi
    fi

    # Fail fast if the EnforceTls write does not succeed: a stale config would leave
    # EnforceTls unset, which the gateway treats as "enforce TLS", silently rejecting
    # the plain connections this setting is meant to allow.
    if ! jq --argjson enforceTls "$enforceTls" '.EnforceTls = $enforceTls' "$configFile" > "$configFile.tmp"; then
        echo "Error: failed to write EnforceTls to the gateway configuration file." >&2
        exit 1
    fi
    mv "$configFile.tmp" "$configFile"

    if [ "${START_POSTGRESQL:-}" = "true" ]; then
        if hostConfigFile="$(mktemp /tmp/documentdb_host_config_XXXXXX.json)" \
                && write_host_config false \
                && jq --arg hostConfig "$hostConfigFile" '.DynamicConfigurationFile = $hostConfig' \
                    "$configFile" > "$configFile.tmp" \
                && mv "$configFile.tmp" "$configFile"; then
            :
        else
            echo "Warning: could not set up the gateway host configuration file; requests will not fail fast while PostgreSQL is down." >&2
            rm -f "${hostConfigFile:-}" "$configFile.tmp"
            hostConfigFile=""
        fi
    fi

    configure_usage_metrics
}

# This bridge is local-image only. The bundled collector or a separate
# receiver supplies the metadata path; collection requires an installed receiver.
# A subshell keeps sourced emitter defaults and temporary state out of startup.
configure_usage_metrics() (
    local metadata_file="${DOCUMENTDB_USAGE_METRICS_METADATA_FILE:-}"
    local metadata_dir metadata_tmp="" config_tmp="" version="unknown" platform arch
    local flag name script_dir uid gid
    local warning="[TELEMETRY] Usage metrics bridge is inactive; companion setup or telemetry configuration is unavailable or conflicts with operator settings."

    # No receiver path means no filesystem work, including in older images.
    if [ -z "$metadata_file" ]; then
        if flag="$(documentdb_local_parse_boolish "${DOCUMENTDB_ERROR_TELEMETRY:-false}" 2>/dev/null)" && [ "$flag" = true ]; then
            printf '%s\n' "$warning" >&2 || true
        fi
        return 0
    fi

    # Never use elevated permissions on an operator-controlled path. Only the
    # fixed shared tmpfs directory may need its initial root ownership changed.
    metadata_dir="${metadata_file%/*}"
    if [[ "$metadata_file" != /* ]] || [ -z "${metadata_file##*/}" ] \
            || [ -L "$metadata_file" ] || [ -d "$metadata_file" ] \
            || { [ -e "$metadata_file" ] && [ ! -f "$metadata_file" ]; } \
            || [ "$metadata_file" = "${configFile:-}" ] \
            || { [ -e "$metadata_file" ] && [ "$metadata_file" -ef "${configFile:-}" ]; }; then
        printf '%s\n' "$warning" >&2 || true
        return 0
    fi
    if [ "$metadata_file" = /run/documentdb-usage/source.json ] \
            && { [ ! -d "$metadata_dir" ] || [ ! -w "$metadata_dir" ]; }; then
        if ! { uid="$(id -u)" && gid="$(id -g)" \
                && sudo -n install -d -m 0755 -o "$uid" -g "$gid" -- /run/documentdb-usage; } 2>/dev/null; then
            printf '%s\n' "$warning" >&2 || true
            return 0
        fi
    elif ! (umask 022; mkdir -p -- "$metadata_dir") 2>/dev/null; then
        printf '%s\n' "$warning" >&2 || true
        return 0
    fi

    # Reset stale consent before checking any opt-outs or operator conflicts.
    # This first write deliberately needs no jq, so a missing/broken jq cannot
    # leave a previously active source enabled across a restart.
    if ! { metadata_tmp="$(mktemp "$metadata_dir/.source.XXXXXX")" \
            && printf '{"active":false,"version":"unknown","platform":"unknown","arch":"unknown"}\n' > "$metadata_tmp" \
            && chmod 0644 "$metadata_tmp" \
            && mv -fT -- "$metadata_tmp" "$metadata_file"; } 2>/dev/null; then
        rm -f -- "$metadata_tmp" 2>/dev/null || true
        printf '%s\n' "$warning" >&2 || true
        return 0
    fi

    if ! flag="$(documentdb_local_parse_boolish "${DOCUMENTDB_ERROR_TELEMETRY-true}" 2>/dev/null)" || [ "$flag" != true ]; then
        return 0
    fi
    # Reuse the canonical opt-out and CI policy, including the resolved CLI
    # setting. Sourcing defines helpers only, never the network emission loop.
    if ! { script_dir="$(dirname "${BASH_SOURCE[0]}")" \
            && . "$script_dir/../usage_telemetry.sh" \
            && usage_telemetry_enabled; } >/dev/null 2>&1; then
        return 0
    fi

    for name in OTEL_METRICS_ENABLED OTEL_EXPORTER_OTLP_ENDPOINT \
            OTEL_EXPORTER_OTLP_METRICS_ENDPOINT OTEL_METRIC_EXPORT_INTERVAL \
            OTEL_EXPORTER_OTLP_METRICS_TIMEOUT OTEL_EXPORTER_OTLP_TIMEOUT; do
        if [ -n "${!name+set}" ]; then
            printf '%s\n' "$warning" >&2 || true
            return 0
        fi
    done
    flag="$(documentdb_local_parse_boolish "${ENABLE_TELEMETRY:-$(documentdb_local_setting_default ENABLE_TELEMETRY)}" 2>/dev/null)" || flag=false
    if [ -n "${DOCUMENTDB_CONFIG_FILE+set}" ] || [ "$flag" = true ]; then
        printf '%s\n' "$warning" >&2 || true
        return 0
    fi
    if ! jq -e 'type == "object" and (.TelemetryOptions == null or
            ((.TelemetryOptions | type) == "object" and .TelemetryOptions.Metrics == null))' \
            "$configFile" >/dev/null 2>&1; then
        # Some releases ship a disabled metrics block. It is an image default,
        # not an operator exporter, only when copied unchanged from the fixed
        # bundled template. Custom configuration and environment always win.
        if [ "${CONFIG_DIR:-}" != /home/documentdb/gateway/pg_documentdb_gw ] \
                || ! usage_metrics_inherits_disabled_defaults "$configFile" \
                    /home/documentdb/gateway/pg_documentdb_gw/SetupConfiguration.json; then
            printf '%s\n' "$warning" >&2 || true
            return 0
        fi
    fi

    version="$(usage_telemetry_version)" || version=unknown
    IFS=$' \t\r\n' read -r version name <<< "$version" || version=unknown
    version="${version:-unknown}"
    platform="$(usage_telemetry_platform)" || platform=unknown
    arch="$(uname -m 2>/dev/null)" || arch=unknown

    # Stage both writes in their destination directories. Publish a valid source
    # before enabling metrics; if the config commit fails, revoke it best effort.
    if { config_tmp="$(mktemp "${configFile}.usage.XXXXXX")" \
            && jq '.TelemetryOptions.Metrics = {Enabled: true,
                OtlpEndpoint: "http://127.0.0.1:4317", ExportIntervalMs: 60000,
                ExportTimeoutMs: 1000}' "$configFile" > "$config_tmp" \
            && chmod 0600 "$config_tmp" \
            && metadata_tmp="$(mktemp "$metadata_dir/.source.XXXXXX")" \
            && jq -n --arg version "$version" --arg platform "$platform" --arg arch "$arch" \
                '{active: true, version: $version, platform: $platform, arch: $arch}' > "$metadata_tmp" \
            && chmod 0644 "$metadata_tmp" \
            && mv -fT -- "$metadata_tmp" "$metadata_file"; } 2>/dev/null; then
        if mv -fT -- "$config_tmp" "$configFile" 2>/dev/null; then
            return 0
        fi
        if metadata_tmp="$(mktemp "$metadata_dir/.source.XXXXXX")" 2>/dev/null; then
            { printf '{"active":false,"version":"unknown","platform":"unknown","arch":"unknown"}\n' > "$metadata_tmp" \
                && chmod 0644 "$metadata_tmp" \
                && mv -fT -- "$metadata_tmp" "$metadata_file"; } 2>/dev/null || true
        fi
    fi
    rm -f -- "$config_tmp" "$metadata_tmp" 2>/dev/null || true
    printf '%s\n' "$warning" >&2 || true
    return 0
)

usage_metrics_inherits_disabled_defaults() {
    jq -e --slurpfile template "$2" '
        type == "object" and ($template | length) == 1 and
        (.TelemetryOptions.Metrics | type) == "object" and
        .TelemetryOptions.Metrics == {Enabled: false,
            OtlpEndpoint: "http://localhost:4317", ExportIntervalMs: 15000} and
        .TelemetryOptions.Metrics == $template[0].TelemetryOptions.Metrics
    ' "$1" >/dev/null 2>&1
}

write_host_config() {
    printf '{"SendShutdownResponses": "%s"}\n' "$1" > "$hostConfigFile.tmp" \
        && chmod 644 "$hostConfigFile.tmp" \
        && mv -f "$hostConfigFile.tmp" "$hostConfigFile"
}
