# shellcheck shell=bash
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.
#
# lib/cli.sh: command line, setting defaults and validation.
#
# Sourced by emulator_entrypoint.sh; defines functions only.

# Print help message
usage() {
    local d_gw d_pg d_user d_data d_init d_log d_tls d_toast
    d_gw="$(documentdb_local_setting_default DOCUMENTDB_PORT)"
    d_pg="$(documentdb_local_setting_default POSTGRESQL_PORT)"
    d_user="$(documentdb_local_setting_default USERNAME)"
    d_data="$(documentdb_local_setting_default DATA_PATH)"
    d_init="$(documentdb_local_setting_default INIT_DATA_PATH)"
    d_log="$(documentdb_local_setting_default LOG_LEVEL)"
    d_tls="$(documentdb_local_setting_default TLS_MODE)"
    d_toast="$(documentdb_local_setting_default DOCUMENTDB_TOAST_COMPRESSION)"
    cat << EOF
Launches DocumentDB

Optional arguments:
  -h, --help            Display information on available configuration
    --cert-path [PATH]    Specify a path to a PEM certificate or PKCS#12 bundle mounted in the container.
                        PEM certificates must be provided together with --key-file.
                                                A .pfx or .p12 bundle must contain its own key; do not set --key-file.
                        Overrides CERT_PATH environment variable.
    --cert-password-file [PATH]
                                                Read the bundle password from the first line of a mounted secret file.
                                                Omit for an empty password. Overrides CERT_PASSWORD_FILE.
  --key-file [PATH]     Specify the PEM private key that matches --cert-path. You need to mount this file into the
                        container (e.g. if KEY_FILE=/mykey.key, you'd add an option like the following to your
                        docker run: --mount type=bind,source=./mykey.key,target=/mykey.key)
                        Overrides KEY_FILE environment variable.
  --data-path [PATH]    Specify a directory for data. Frequently used with docker run --mount option
                        (e.g. if DATA_PATH=/usr/documentdb/data, you'd add an option like the following to your
                        docker run: --mount type=bind,source=./.local/data,target=/usr/documentdb/data)
                        Defaults to ${d_data}
                        When the image starts PostgreSQL, must not contain
                        spaces, tabs, newlines, backslashes or any of * ? [
                        Overrides DATA_PATH environment variable.
                        Fast first boot: the image ships a pre-initialized
                        data directory that Docker copies into fresh NAMED or
                        ANONYMOUS volumes on /data; empty custom paths are
                        populated from it too. A bind-mounted host directory
                        on /data is NOT populated by Docker, so its first
                        boot runs full initialization and is slower. The
                        cluster's locale/encoding are fixed inside the
                        pre-built directory; only a full re-initialization
                        re-reads locale environment variables.
                        If PostgreSQL reports a permission error on files a
                        previously interrupted start left behind, set
                        DOCUMENTDB_FORCE_OWNERSHIP_REPAIR=true to force a
                        full recursive ownership repair on the next start.
                        A leftover postmaster.pid from an unclean stop
                        (docker kill, OOM, host crash) is removed on the next
                        start when this image's directory lock shows its
                        postmaster wrote it. That trusts the volume's flock,
                        so a volume shared by several hosts is unsupported.
                        Any other postmaster.pid refuses
                        to start, because a container without the lock (an
                        older image) may still be serving the volume. Once no
                        other container uses it, create or recreate the
                        container with
                        DOCUMENTDB_FORCE_REMOVE_STALE_POSTMASTER_PID=true
                        (docker start cannot add it) to remove the file; it
                        stays in force on every later start until removed.
  --documentdb-port     The port of the DocumentDB endpoint on the container. 
                        You still need to publish this port (e.g. -p ${d_gw}:${d_gw}).
                        Defaults to ${d_gw}
                        Overrides DOCUMENTDB_PORT environment variable.
  --enable-telemetry <true|false>
                        Export the gateway's operational metrics over OpenTelemetry OTLP to the
                        collector at OTEL_EXPORTER_OTLP_ENDPOINT (default http://localhost:4317,
                        which resolves inside this container). true sets OTEL_METRICS_ENABLED=true
                        unless it is already set; other OTEL_* variables reach the gateway unchanged.
                        This is a separate setting from the anonymous usage telemetry below:
                        ENABLE_TELEMETRY=false does not turn that off. Use --usage-telemetry false for it.
                        Defaults to $(documentdb_local_setting_default ENABLE_TELEMETRY).
                        Overrides ENABLE_TELEMETRY environment variable.
  --usage-telemetry <true|false>
                        Anonymous usage telemetry that reports only this image's version, platform
                        and CPU architecture at startup and periodically, so the project can count
                        running deployments. No database, collection or user names, queries, document
                        contents or credentials are ever sent. Separate from --enable-telemetry,
                        which controls the gateway's operational metrics.
                        Defaults to $(documentdb_local_setting_default DOCUMENTDB_USAGE_TELEMETRY) (on). Skipped when CI, GITHUB_ACTIONS or
                        TF_BUILD is set in this container; docker run does not forward those
                        from the host, so in a pipeline set this to false explicitly.
                        Overrides DOCUMENTDB_USAGE_TELEMETRY environment variable.
                        DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT and DOCUMENTDB_USAGE_TELEMETRY_INTERVAL_S
                        tune where and how often it reports. Details in
                        /home/documentdb/PRIVACY.md in this container, or
                        https://github.com/documentdb/documentdb/blob/main/documentdb-local/PRIVACY.md
  --disable-usage-telemetry
                        Turn off the usage telemetry above. Equivalent to --usage-telemetry false.
                        Setting NO_ANALYTICS=1 or DO_NOT_TRACK=1 also turns it off and wins
                        over any enable.
  --log-level           The verbosity of the gateway's logs; quiet still shows errors.
                        Overrides LOG_LEVEL environment variable. DOCUMENTDB_LOG_LEVEL, then
                        RUST_LOG, override both when set (each takes a tracing filter such
                        as documentdb_gateway=debug).
                          $(documentdb_local_setting_allowed LOG_LEVEL)
                        Defaults to ${d_log}.
  --username            Specify the username for the DocumentDB.
                        Defaults to ${d_user}
                        Overrides USERNAME environment variable.
  --password            Password for the DocumentDB user. REQUIRED.
                        Overrides PASSWORD environment variable; both are visible to docker inspect.
                        DOCUMENTDB_ALLOW_DEFAULT_PASSWORD=true gives a newly created user the public default (evaluation only).
                        On an existing data volume the user's password is reset to this value on every boot;
                        to manage it from a client instead, start with --create-user false.
                        A value that starts with an option name (such as --help) has to come from
                        PASSWORD or PASSWORD_FILE.
                        Not needed with --create-user false unless data is loaded.
  --password-file       File holding the password, e.g. a Docker or Kubernetes secret (preferred:
                        unlike PASSWORD it stays out of docker inspect). One trailing LF or CRLF is dropped.
                        Overrides PASSWORD_FILE environment variable; cannot be combined with PASSWORD.
  --create-user         Specify whether to create a user. 
                        Defaults to $(documentdb_local_setting_default CREATE_USER).
  --start-pg            Start PostgreSQL (default: $(documentdb_local_setting_default START_POSTGRESQL)).
                        On process loss, enable shutdown responses after a short
                        grace period; exit 1 if still down after
                        DOCUMENTDB_POSTMASTER_EXIT_TIMEOUT seconds (default 20).
                        Advanced/test use only: false requires PostgreSQL listening
                        on localhost at --pg-port. Skips server setup and
                        --toast-compression; getParameter returns undefined-function
                        rather than unsupported-command.
  --pg-port             Specify the port for the PostgreSQL server.
                        Defaults to ${d_pg}.
                        Overrides POSTGRESQL_PORT environment variable.
  --owner               Specify the owner of the DocumentDB.
                        Overrides OWNER environment variable.
                        Defaults to the current user.
  --allow-external-connections [true|false]
                        Open the container's internal PostgreSQL server to all
                        interfaces (listen_addresses='*' + a permissive pg_hba
                        entry). This does NOT affect the gateway, which always
                        listens on all interfaces on the DocumentDB port; it
                        only exposes the backend PostgreSQL port directly.
                        Defaults to $(documentdb_local_setting_default ALLOW_EXTERNAL_CONNECTIONS).
                        Overrides ALLOW_EXTERNAL_CONNECTIONS environment variable.
  --init-data [true|false]
                        Enable initialization with built-in sample data.
                        Seeded once per data volume (on a fresh volume); re-create the
                        volume to seed again.
                        Defaults to false.
                        Overrides INIT_DATA environment variable.
  --init-data-path [PATH]
                        Specify a directory containing JavaScript files for database initialization.
                        Files will be executed in alphabetical order using mongosh.
                        Runs once per data volume (on a fresh volume, never on one that already
                        holds collections), so scripts should be idempotent; a failed run is not
                        retried on restart and keeps the container unhealthy. To re-run, start
                        with a fresh data volume.
                        Defaults to ${d_init}
                        Overrides INIT_DATA_PATH environment variable.
  --skip-init-data      Skip initialization with built-in sample data.
                        Legacy alias for --init-data false.
                        Does not affect --init-data-path; custom data is
                        still loaded once per fresh data volume.
                        Overrides SKIP_INIT_DATA environment variable.
  --disable-extended-rum
                        Deprecated and ignored: extended_rum is always enabled
                        when a data volume is initialized. Accepted for
                        compatibility through either this flag or the
                        DISABLE_EXTENDED_RUM environment variable, and will be
                        removed in the next minor release. To use the plain rum
                        access method instead, set the PostgreSQL setting
                        documentdb.alternate_index_handler_name = 'rum' in the
                        data volume's postgresql.conf and restart the
                        container. That is the only route that reaches every
                        gateway connection: the gateway pools PostgreSQL
                        sessions per authenticated user, so a per-role setting
                        covers one role and skips already-pooled sessions, and
                        a mongosh client never holds a PostgreSQL session of
                        its own.
  --toast-compression [lz4|pglz|default]
                        Compression used for values the container's PostgreSQL
                        stores out of line (TOAST). ${d_toast} (the default)
                        decompresses faster for large documents; pglz is
                        PostgreSQL's built-in method; default leaves the
                        server's own setting alone. Affects newly written
                        values only. Values written with lz4 are readable
                        only by lz4-capable PostgreSQL builds (the images
                        this entrypoint ships in include lz4). Applies only
                        when this container starts PostgreSQL; with
                        --start-pg false it is validated and then ignored
                        with a warning.
                        Overrides DOCUMENTDB_TOAST_COMPRESSION environment variable.
  --tlsMode [MODE]      Set the TLS mode for client connections.
                        Supported modes: disabled, allowTLS, requireTLS.
                        By default, the gateway accepts both plain and TLS connections (${d_tls}).
                        disabled behaves the same as allowTLS; the gateway has no plain-only mode.
                        When set to requireTLS, plain (non-TLS) connections are rejected.
                        Overrides TLS_MODE environment variable.
EOF
}

documentdb_local_is_flag() {
    case "$1" in
        --disable-usage-telemetry|--disable-extended-rum|--skip-init-data|-h|--help) return 0 ;;
    esac
    documentdb_local_setting_row_by_flag "$1" >/dev/null
}

parse_args() {
    # Handle arguments. Every value flag is looked up in the settings table and
    # exported as its environment variable, so child processes see CLI values as
    # env. Only the flags that are not "one flag, one value" are spelled here.
    while [ $# -gt 0 ]; do
        case "$1" in
            -h|--help)
                usage
                exit 0 ;;
            --skip-init-data)
                # Legacy alias for --init-data false; the two variables are
                # reconciled below.
                export INIT_DATA=false
                export SKIP_INIT_DATA=true
                shift
                continue ;;
            --disable-extended-rum)
                # Deprecated bare flag retained so existing invocations start.
                export DISABLE_EXTENDED_RUM=true
                shift
                continue ;;
            --disable-usage-telemetry)
                # Negative spelling of --usage-telemetry false, matching the
                # standard opt-out wording users expect.
                export DOCUMENTDB_USAGE_TELEMETRY=false
                shift
                continue ;;
        esac
        if ! _setting_row="$(documentdb_local_setting_row_by_flag "$1")"; then
            # Never echo a value: --password=SECRET or a stray secret would land in the logs.
            if [[ $1 != -* ]]; then
                echo "Unexpected argument; a value must follow its flag (the value is not shown)." >&2
            elif [[ $1 == *=* ]] && documentdb_local_setting_row_by_flag "${1%%=*}" >/dev/null; then
                echo "${1%%=*} takes its value as the next argument, not after '='." >&2
            elif [[ $1 == *=* ]] && documentdb_local_is_flag "${1%%=*}"; then
                echo "${1%%=*} takes no value." >&2
            else
                # A value can start with '-' too (--password a -b), so not even the name.
                echo "Unknown option (not shown); run with --help for the options." >&2
            fi
            exit 1
        fi
        _setting_var="${_setting_row#*|}"
        _setting_var="${_setting_var%%|*}"
        # A flag as the value means the real value is missing (--username --password x).
        if [ $# -lt 2 ] || [ -z "$2" ] || documentdb_local_is_flag "${2%%=*}"; then
            # A missing or empty value would read as "not set" and take the
            # default silently; fail loudly instead.
            _setting_allowed="$(documentdb_local_setting_allowed "${_setting_var}")"
            echo "$1 requires a value${_setting_allowed:+: ${_setting_allowed}}." >&2
            if [ $# -ge 2 ] && [ -n "$2" ]; then
                echo "The next argument was read as an option; a value that starts with an option name has to come from the ${_setting_var} environment variable$([ "${_setting_var}" != PASSWORD ] || echo ' or PASSWORD_FILE')." >&2
            fi
            exit 1
        fi
        export "${_setting_var}=$2"
        shift 2
    done
    unset _setting_row _setting_var _setting_allowed
}

setting_is_explicit() {
    case "${DOCUMENTDB_LOCAL_EXPLICIT}" in
        *" $1 "*) return 0 ;;
        *) return 1 ;;
    esac
}

apply_setting_defaults() {
    # Empty would silently become allowTLS and accept plaintext; other settings may be empty.
    if [[ -v TLS_MODE && -z $TLS_MODE ]]; then
        echo "Error: TLS_MODE is set but empty; use one of $(documentdb_local_setting_allowed TLS_MODE), or unset it." >&2
        exit 1
    fi

    # Docker and Kubernetes secrets: a mounted file keeps the password out of docker inspect.
    if [ -n "${PASSWORD_FILE:-}" ]; then
        if [ -n "${PASSWORD:-}" ]; then
            echo "Error: set either PASSWORD (--password) or PASSWORD_FILE (--password-file), not both." >&2
            exit 1
        fi
        if [ ! -f "$PASSWORD_FILE" ] || [ ! -r "$PASSWORD_FILE" ]; then
            echo "Error: PASSWORD_FILE '$PASSWORD_FILE' is not a readable file." >&2
            exit 1
        fi
        # As documentdb_read_password in the packaged tools: read -d '' succeeds only on a NUL, which
        # $(< ...) would drop silently; one trailing LF or CRLF goes, a Windows-edited secret keeps working.
        if IFS= read -r -d '' PASSWORD < "$PASSWORD_FILE"; then
            echo "Error: PASSWORD_FILE '$PASSWORD_FILE' contains a NUL byte." >&2
            exit 1
        fi
        if [[ $PASSWORD == *$'\n' ]]; then
            PASSWORD="${PASSWORD%?}"
            [[ $PASSWORD != *$'\r' ]] || PASSWORD="${PASSWORD%?}"
        fi
        if [ -z "$PASSWORD" ]; then
            echo "Error: PASSWORD_FILE '$PASSWORD_FILE' is empty." >&2
            exit 1
        fi
        if ! password_is_usable "$PASSWORD"; then
            echo "Error: PASSWORD_FILE '$PASSWORD_FILE' ${DOCUMENTDB_LOCAL_PASSWORD_RULE}" >&2
            exit 1
        fi
        # Consumed: the ownership repair re-runs this script, which would see both.
        export PASSWORD
        unset PASSWORD_FILE
    fi

    # Record which settings the operator supplied (CLI flag or non-empty
    # environment variable) BEFORE any default is applied. Two things read this:
    # the default-password refusal, and the TOAST resolution, which fails
    # loudly on an explicit request the build cannot honour but degrades quietly
    # for the built-in default.
    # The ownership repair re-runs this script with the defaults below exported;
    # the inherited record keeps them from passing as supplied.
    if [ -z "${DOCUMENTDB_LOCAL_EXPLICIT:-}" ]; then
        DOCUMENTDB_LOCAL_EXPLICIT=" "
        for _setting_row in "${DOCUMENTDB_LOCAL_SETTINGS[@]}"; do
            IFS='|' read -r _f _setting_var _setting_default _setting_type _setting_label <<< "${_setting_row}"
            if [ -n "${!_setting_var:-}" ]; then
                DOCUMENTDB_LOCAL_EXPLICIT="${DOCUMENTDB_LOCAL_EXPLICIT}${_setting_var} "
            elif [ -n "${_setting_default}" ] && [ "${_setting_var}" != "DOCUMENTDB_TOAST_COMPRESSION" ]; then
                # Inside the image the Dockerfile's ENV block already supplies these;
                # the table default is what makes a source-checkout run work.
                export "${_setting_var}=${_setting_default}"
            fi
        done
        export DOCUMENTDB_LOCAL_EXPLICIT
    fi

    # The built-in password is public; a defaulted username behind a real one is harmless.
    if ! setting_is_explicit PASSWORD; then
        if [ "${DOCUMENTDB_ALLOW_DEFAULT_PASSWORD:-false}" = "true" ]; then
            echo "WARNING: DOCUMENTDB_ALLOW_DEFAULT_PASSWORD=true: no password supplied, so the public built-in password '$(documentdb_local_setting_default PASSWORD)' is used to create user '${USERNAME}' (an existing user keeps its password; --create-user false creates none). Anyone who knows it can log in; use this only for short-lived local evaluation." >&2
        elif [ "${CREATE_USER}" = "false" ]; then
            # No user is created, so nothing gets the public password; loading data still needs the real one.
            export PASSWORD=""
        else
            cat >&2 <<'EOF'
Error: no password was supplied. Set PASSWORD_FILE to a mounted secret file, set PASSWORD (docker run -e PASSWORD=<password> ...), or pass --password <password>.
On an existing data volume, the supplied password replaces the user's current one.
For short-lived local evaluation only, DOCUMENTDB_ALLOW_DEFAULT_PASSWORD=true gives a newly created user the public built-in password.
EOF
            exit 1
        fi
    fi

    # Creating or resetting the user with it would store a password no client can send.
    if [ "${CREATE_USER}" != "false" ] && setting_is_explicit PASSWORD && ! password_is_usable "$PASSWORD"; then
        echo "Error: the password (PASSWORD, --password or PASSWORD_FILE) ${DOCUMENTDB_LOCAL_PASSWORD_RULE}" >&2
        exit 1
    fi

    # The one computed default: the user this process runs as.
    export OWNER=${OWNER:-$(whoami)}

    # The shared launcher expands the data path unquoted, so "/data " or "/data*" empties the /data volume.
    # Refused here, before reset_runtime_state makes the first write.
    if [ "$START_POSTGRESQL" = "true" ]; then
        case "$DATA_PATH" in
            *[$' \t\n']*)
                echo "Error: data path '$DATA_PATH' contains whitespace. Check --data-path / DATA_PATH for a stray space, for example at the end of an env-file line." >&2
                exit 1 ;;
            *\**|*\?*|*\[*|*\\*)
                echo "Error: data path '$DATA_PATH' contains *, ?, [ or a backslash, which the shell would expand to another directory. Use a path without them." >&2
                exit 1 ;;
        esac
    fi
}

validate_settings() {
    # Validate every set value against its declared type. An empty value counts
    # as unset (INIT_DATA, CERT_PATH and KEY_FILE are legitimately empty).
    # Unsigned integers are also normalized to base 10 so a zero-padded value
    # such as "010260" cannot be read as octal by a later $(( )).
    for _setting_row in "${DOCUMENTDB_LOCAL_SETTINGS[@]}"; do
        IFS='|' read -r _f _setting_var _setting_default _setting_type _setting_label <<< "${_setting_row}"
        _setting_value="${!_setting_var:-}"
        [ -n "${_setting_value}" ] || continue
        case "${_setting_type}" in
            uint)
                if ! [[ "${_setting_value}" =~ ^[0-9]+$ ]]; then
                    echo "Invalid ${_setting_label} value, must be a number" >&2
                    exit 1
                fi
                # Only the ports are uint; $(( )) wraps a long value (18446744073709578633 is 27017) past the range check.
                if ! [[ "${_setting_value}" =~ ^0*[0-9]{1,5}$ ]]; then
                    echo "Error: ${_setting_var} is out of range; use 1-65535." >&2
                    exit 1
                fi
                export "${_setting_var}=$((10#${_setting_value}))" ;;
            bool)
                if [ "${_setting_value}" != "true" ] && [ "${_setting_value}" != "false" ]; then
                    echo "Invalid ${_setting_label} value ${_setting_value}, must be true or false" >&2
                    exit 1
                fi ;;
            boolish)
                # Accept any reasonable spelling and normalize it, rather than
                # aborting: every boolish setting is an off switch, so rejecting
                # an unusual spelling would make turning the feature off break
                # the container instead.
                if ! _setting_normalized="$(documentdb_local_parse_boolish "${_setting_value}")"; then
                    echo "Warning: unrecognized ${_setting_label} value; treating it as false. Use true or false." >&2
                fi
                export "${_setting_var}=${_setting_normalized}" ;;
            enum:*)
                # One member, not a run of them: "allowTLS,requireTLS" is a substring of the list.
                if [[ "${_setting_value}" == *,* || ",${_setting_type#enum:}," != *",${_setting_value},"* ]]; then
                    echo "Invalid ${_setting_label} value, must be one of: $(documentdb_local_setting_allowed "${_setting_var}")" >&2
                    exit 1
                fi ;;
        esac
    done
    unset _setting_row _f _setting_var _setting_default _setting_type _setting_label _setting_value _setting_normalized

    # Cross-setting rules the table cannot express.
    if is_pkcs12_bundle; then
        if [ -n "${KEY_FILE:-}" ]; then
            echo "Error: a PKCS#12 bundle supplies its own key; omit KEY_FILE." >&2
            exit 1
        fi
    elif [ -n "${CERT_PASSWORD_FILE:-}" ]; then
        echo "Error: CERT_PASSWORD_FILE requires a .pfx or .p12 certificate bundle." >&2
        exit 1
    elif { [ -n "${CERT_PATH:-}" ] && [ -z "${KEY_FILE:-}" ]; } || \
       { [ -z "${CERT_PATH:-}" ] && [ -n "${KEY_FILE:-}" ]; }; then
        echo "Error: Both CERT_PATH and KEY_FILE must be set together, or neither should be set." >&2
        exit 1
    fi
    # Caught here, a bad port fails in a second instead of after the 60 s gateway wait or as a gateway panic.
    for _port_var in DOCUMENTDB_PORT POSTGRESQL_PORT; do
        if [ "${!_port_var}" -lt 1 ] || [ "${!_port_var}" -gt 65535 ]; then
            echo "Error: $_port_var is out of range; use 1-65535." >&2
            exit 1
        fi
    done
    unset _port_var
    # --start-pg false still expects PostgreSQL on localhost at the PostgreSQL port.
    if [ "$DOCUMENTDB_PORT" -eq "$POSTGRESQL_PORT" ]; then
        echo "Error: the gateway port and the PostgreSQL port must differ." >&2
        exit 1
    fi

    # prepare_data_path checks it again after the repair, which can expose it.
    init_data_path_awaits_repair || check_init_data_path

    # SKIP_INIT_DATA is the legacy negative spelling of INIT_DATA. Reconcile
    # once, then only INIT_DATA is consulted: an unset INIT_DATA follows
    # SKIP_INIT_DATA (false enables sample data), and SKIP_INIT_DATA is rewritten
    # from the result so both read consistently.
    export SKIP_INIT_DATA=${SKIP_INIT_DATA:-}
    if [ -n "$SKIP_INIT_DATA" ] && [ "$SKIP_INIT_DATA" != "true" ] && [ "$SKIP_INIT_DATA" != "false" ]; then
        echo "Invalid skip-init-data value $SKIP_INIT_DATA, must be true or false" >&2
        exit 1
    fi
    if [ -z "${INIT_DATA:-}" ]; then
        if [ "$SKIP_INIT_DATA" = "false" ]; then
            export INIT_DATA=true
        else
            export INIT_DATA=false
        fi
    fi
    if [ "$INIT_DATA" = "true" ]; then
        export SKIP_INIT_DATA=false
    else
        export SKIP_INIT_DATA=true
    fi

    # The gateway reads DOCUMENTDB_LOG_LEVEL, then RUST_LOG, never LOG_LEVEL.
    # Either one the operator set wins, unless blank (the gateway ignores a blank one);
    # "quiet" is "error" so runtime failures still show.
    local operator_filter="${DOCUMENTDB_LOG_LEVEL:-}${RUST_LOG:-}"
    if [ -z "${operator_filter//[[:space:]]/}" ]; then
        if [ "$LOG_LEVEL" = "quiet" ]; then
            export DOCUMENTDB_LOG_LEVEL=error
        else
            export DOCUMENTDB_LOG_LEVEL="$LOG_LEVEL"
        fi
    fi

    # Still accepted so existing invocations start; nothing reads it any more.
    if [ "${DISABLE_EXTENDED_RUM:-}" = "true" ]; then
        echo "Warning: --disable-extended-rum (DISABLE_EXTENDED_RUM) is deprecated and has no effect; documentdb_extended_rum is always enabled for a data volume this image initializes. To use the plain rum access method instead, set documentdb.alternate_index_handler_name = 'rum' in the data volume's postgresql.conf and restart the container. This option will be removed in the next minor release." >&2
    fi
    unset DISABLE_EXTENDED_RUM

    # The gateway reads OTEL_METRICS_ENABLED, not ENABLE_TELEMETRY. A value the
    # operator set explicitly wins over --enable-telemetry.
    if [ "${ENABLE_TELEMETRY:-}" = "true" ] && [ -z "${OTEL_METRICS_ENABLED:-}" ]; then
        export OTEL_METRICS_ENABLED=true
    fi
}

check_credentials() {
    echo "Using username: $USERNAME"
    echo "Using owner: $OWNER"
    echo "Using data path: $DATA_PATH"

    # First-boot data-initialization markers.
    # Markers live inside the persistent data dir ($DATA_PATH) so they survive container
    # restarts, `docker compose down && up`, host reboots, and volume backups. They make data
    # initialization one-shot and prevent the restart loop caused by re-running non-idempotent
    # seed scripts against already-seeded data. Like common database container images,
    # initialization runs only on a fresh data directory; to re-initialize, start the container
    # with an empty/new data volume.
    INIT_MARKER_DIR="$DATA_PATH/.documentdb-local"
    custom_attempt_marker="$INIT_MARKER_DIR/custom_data_attempted"
    custom_success_marker="$INIT_MARKER_DIR/custom_data_succeeded"
    sample_init_marker="$INIT_MARKER_DIR/sample_data_initialized"

    # Reject a username the gateway would refuse at authentication time (a
    # BlockedRolePrefix) before starting anything, so the container never reports
    # ready with a user that can never authenticate. Pass CONFIG_DIR explicitly:
    # the validator's own default resolves to the legacy layout, while the gateway
    # is started from $CONFIG_DIR/SetupConfiguration.json (see write_gateway_config).
    USERNAME_IN_USE=false bash "$entrypoint_dir/documentdb_validate_username.sh" \
        "$USERNAME" "$CONFIG_DIR/SetupConfiguration.json" || exit 1
}

# PostgreSQL's own name rules apply only if the name is created or logged in
# with: user creation, or a seed that will run (lib/serve.sh skips a seed whose
# marker exists). Called once the data directory is readable.
check_username_in_use() {
    if [ "$CREATE_USER" != "false" ] \
            || { [ "$INIT_DATA" = "true" ] && [ ! -f "$sample_init_marker" ]; } \
            || { has_init_scripts && [ ! -f "$custom_attempt_marker" ] && [ ! -f "$custom_success_marker" ]; }; then
        USERNAME_IN_USE=true bash "$entrypoint_dir/documentdb_validate_username.sh" \
            "$USERNAME" "$CONFIG_DIR/SetupConfiguration.json" || exit 1
    fi
}

# A typo'd path used to load nothing and say only "No initialization data loaded."
# An unreadable one loaded nothing either.
check_init_data_path() {
    # The default may simply be absent; a mount there has to be usable.
    [ "$INIT_DATA_PATH" != "$(documentdb_local_setting_default INIT_DATA_PATH)" ] || [ -e "$INIT_DATA_PATH" ] || return 0
    [ -d "$INIT_DATA_PATH" ] && [ -r "$INIT_DATA_PATH" ] && [ -x "$INIT_DATA_PATH" ] && return 0
    echo "Error: --init-data-path / INIT_DATA_PATH '$INIT_DATA_PATH' is not a readable directory in this container; mount your scripts there or fix the path." >&2
    exit 1
}

# The repair can only make usable a path inside the data directory, and only when
# part of it cannot be searched or read yet. Both paths are resolved first: either
# may reach the data directory through a symlink, and -m resolves past a
# directory that cannot be searched yet.
init_data_path_awaits_repair() {
    [ "$START_POSTGRESQL" = "true" ] || return 1
    local real init p
    real="$(readlink -m -- "$DATA_PATH" 2>/dev/null)" || real="$DATA_PATH"
    init="$(readlink -m -- "$INIT_DATA_PATH" 2>/dev/null)" || init="$INIT_DATA_PATH"
    toast_path_inside "$real" "$init" || return 1
    p="$init"
    while [ ! -e "$p" ]; do p="$(dirname "$p")"; done
    [ ! -x "$p" ] || { [ "$p" = "$init" ] && [ ! -r "$p" ]; }
}

DOCUMENTDB_LOCAL_PASSWORD_RULE="must be one line of UTF-8 text without control characters."

# As documentdb_check_password in the packaged tools: the backend passes pure ASCII
# through SASLprep unchecked and clients refuse ASCII controls, so refuse controls
# (C0, DEL, C1) and invalid UTF-8, which jq would turn into U+FFFD. iconv to UTF-16,
# as glibc's UTF-8 to UTF-8 passes code points above U+10FFFF; it starts with an
# empty environment, as an exported variable may hold the password.
password_is_usable() {
    local LC_ALL=C
    [[ -n "$1" && "$1" != *[[:cntrl:]]* && "$1" != *$'\xc2'[$'\x80'-$'\x9f']* ]] || return 1
    [[ "$1" != *[![:print:]]* ]] && return 0
    printf '%s' "$1" | (exec -c iconv -f UTF-8 -t UTF-16) >/dev/null 2>&1
}

# A glob loop, not ls: a large script directory would exceed the argument limit and look empty.
# Regular files only, like init_documentdb_data.sh.
has_init_scripts() {
    local f
    for f in "$INIT_DATA_PATH"/*.js; do
        [ -f "$f" ] && return 0
    done
    return 1
}

# With --create-user false only a supplied password is the user's, never the opt-in default; a data load
# without one has to stop before anything starts. Called, like check_username_in_use, once the data directory is readable.
refuse_passwordless_pending_load() {
    { [ "$CREATE_USER" = "false" ] && ! setting_is_explicit PASSWORD; } || return 0
    if { [ "$INIT_DATA" = "true" ] && [ ! -f "$sample_init_marker" ]; } \
            || { has_init_scripts && [ ! -f "$custom_attempt_marker" ] && [ ! -f "$custom_success_marker" ]; }; then
        echo "Error: loading data needs the password of '$USERNAME', which --create-user false does not set. Supply it with PASSWORD_FILE, PASSWORD or --password." >&2
        exit 1
    fi
}
