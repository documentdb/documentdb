# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Local usage metrics setup, exercised with Bash and real jq in the devcontainer.

No database, receiver, network access, or additional Python packages are needed.
"""

import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


SCRIPTS = Path(__file__).resolve().parents[1]
GATEWAY = SCRIPTS / "lib" / "gateway.sh"
SETTINGS = SCRIPTS / "documentdb_local_settings.sh"
WARNING = (
    "[TELEMETRY] Usage metrics bridge is inactive; companion setup or telemetry "
    "configuration is unavailable or conflicts with operator settings."
)
METRICS = {
    "Enabled": True,
    "OtlpEndpoint": "http://127.0.0.1:4317",
    "ExportIntervalMs": 60000,
    "ExportTimeoutMs": 1000,
}
METRIC_ENV = (
    "OTEL_METRICS_ENABLED",
    "OTEL_EXPORTER_OTLP_ENDPOINT",
    "OTEL_EXPORTER_OTLP_METRICS_ENDPOINT",
    "OTEL_METRIC_EXPORT_INTERVAL",
    "OTEL_EXPORTER_OTLP_METRICS_TIMEOUT",
    "OTEL_EXPORTER_OTLP_TIMEOUT",
)


@unittest.skipUnless(
    sys.platform == "linux" and shutil.which("bash") and shutil.which("jq"),
    "requires devcontainer Bash and jq",
)
class UsageMetricsConfigurationTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.config = self.root / "gateway.json"
        self.metadata = self.root / "shared" / "source.json"
        self.version = self.root / "version.txt"
        self.version.write_text("0.109-0 (build details not reported)\n", encoding="utf-8")
        self.original = {
            "GatewayListenPort": 10260,
            "TelemetryOptions": {
                "ServiceName": "operator-service",
                "Tracing": {"Enabled": False, "OtlpEndpoint": "http://trace.invalid:4317"},
            },
        }
        self.config.write_text(json.dumps(self.original), encoding="utf-8")
        self.config.chmod(0o600)

    def run_setup(self, overrides=None, before="", operation="configure_usage_metrics"):
        # Do not inherit telemetry, CI, endpoints, or credentials from the test
        # runner. Explicit overrides test presence separately from empty values.
        env = {key: os.environ[key] for key in ("PATH", "HOME", "LANG") if key in os.environ}
        env.update({
            "DOCUMENTDB_USAGE_METRICS_METADATA_FILE": str(self.metadata),
            "USAGE_TELEMETRY_VERSION_FILE": str(self.version),
        })
        for key, value in (overrides or {}).items():
            if value is None:
                env.pop(key, None)
            else:
                env[key] = value
        script = (
            'set -euo pipefail\n. "$1"\n. "$2"\nconfigFile="$3"\n'
            + before + "\n" + operation + '\nprintf "startup-continued\\n"\n'
        )
        result = subprocess.run(
            ["bash", "-c", script, "usage-config-test", str(SETTINGS), str(GATEWAY), str(self.config)],
            env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=15,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("startup-continued", result.stdout)
        return result

    def source(self):
        return json.loads(self.metadata.read_text(encoding="utf-8"))

    def assert_inactive(self):
        source = self.source()
        self.assertEqual(set(source), {"active", "version", "platform", "arch"})
        self.assertIs(source["active"], False)
        self.assertEqual(json.loads(self.config.read_text(encoding="utf-8")), self.original)

    def assert_warning(self, result):
        self.assertEqual(result.stderr.strip(), WARNING)

    def seed_active(self):
        self.metadata.parent.mkdir(exist_ok=True)
        self.metadata.write_text('{"active":true,"old":"must disappear"}', encoding="utf-8")

    def test_default_changes_only_metrics_and_publishes_allowlisted_source(self):
        self.run_setup()
        expected = json.loads(json.dumps(self.original))
        expected["TelemetryOptions"]["Metrics"] = METRICS
        self.assertEqual(json.loads(self.config.read_text(encoding="utf-8")), expected)
        self.assertEqual(self.source(), {
            "active": True, "version": "0.109-0",
            "platform": os.uname().sysname.lower(), "arch": os.uname().machine,
        })
        self.assertEqual(stat.S_IMODE(self.metadata.stat().st_mode), 0o644)
        self.assertEqual(stat.S_IMODE(self.metadata.parent.stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(self.config.stat().st_mode), 0o600)
        self.assertEqual(list(self.metadata.parent.glob(".source.*")), [])
        self.assertEqual(list(self.root.glob("gateway.json.usage.*")), [])

    def install_collector(self, source):
        home = self.root / "gateway" / "telemetry"
        (home / "venv" / "bin").mkdir(parents=True)
        (home / "venv" / "bin" / "python3").symlink_to(sys.executable)
        (home / "receiver.py").write_text(source, encoding="utf-8")
        return {"GATEWAY_HOME": str(home.parent)}

    def test_bundled_collector_is_detected_without_compose_environment(self):
        env = self.install_collector("raise SystemExit(0)\n")
        env["DOCUMENTDB_USAGE_METRICS_METADATA_FILE"] = None
        self.run_setup(env, operation='''
prepare_usage_metrics
[[ "$USAGE_METRICS_BUNDLED" = true ]]
[[ "$DOCUMENTDB_USAGE_METRICS_METADATA_FILE" = /run/documentdb-usage/source.json ]]
''')

    def test_explicit_companion_path_prevents_duplicate_bundled_collector(self):
        env = self.install_collector("raise SystemExit(99)\n")
        self.run_setup(env, operation='''
prepare_usage_metrics
[[ "$USAGE_METRICS_BUNDLED" = false ]]
start_usage_metrics
[[ -z "${USAGE_METRICS_PID:-}" ]]
''')

    def test_bundled_collector_opt_out_never_starts_process(self):
        env = self.install_collector("raise SystemExit(99)\n")
        for overrides in ({"DOCUMENTDB_ERROR_TELEMETRY": "false"},
                          {"DOCUMENTDB_USAGE_TELEMETRY": "false"},
                          {"NO_ANALYTICS": "1"}, {"DO_NOT_TRACK": "1"},
                          {"CI": "true"}, {"ENABLE_TELEMETRY": "true"}):
            with self.subTest(overrides=overrides):
                self.run_setup(dict(env, **overrides), operation='''
USAGE_METRICS_HOME="$GATEWAY_HOME/telemetry"
USAGE_METRICS_BUNDLED=true
configure_usage_metrics
start_usage_metrics
[[ -z "${USAGE_METRICS_PID:-}" ]]
''')
                self.assert_inactive()

    def test_collector_exit_does_not_abort_startup_or_cleanup(self):
        env = self.install_collector("raise SystemExit(42)\n")
        self.run_setup(env, operation='''
USAGE_METRICS_HOME="$GATEWAY_HOME/telemetry"
USAGE_METRICS_BUNDLED=true
configure_usage_metrics
start_usage_metrics
[[ -n "$USAGE_METRICS_PID" ]]
wait "$USAGE_METRICS_PID" || true
stop_usage_metrics
[[ -z "$USAGE_METRICS_PID" ]]
''')

    def test_collector_shutdown_reaps_process(self):
        env = self.install_collector(
            "import signal, sys\n"
            "signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))\n"
            "print('collector-ready', flush=True)\n"
            "signal.pause()\n"
        )
        result = self.run_setup(env, operation='''
USAGE_METRICS_HOME="$GATEWAY_HOME/telemetry"
USAGE_METRICS_BUNDLED=true
configure_usage_metrics
start_usage_metrics
collector_pid="$USAGE_METRICS_PID"
stop_usage_metrics
! kill -0 "$collector_pid" 2>/dev/null
''')
        self.assertNotIn("Traceback", result.stderr)

    def test_off_empty_and_malformed_setting_clear_stale_consent(self):
        for value in ("false", "FALSE", "0", "off", "disabled", "", "maybe", "true "):
            with self.subTest(value=value):
                self.seed_active()
                self.run_setup({"DOCUMENTDB_ERROR_TELEMETRY": value})
                self.assert_inactive()

    def test_boolish_on_spellings(self):
        for value in ("TRUE", "1", "yes", "Y", "on", "enable", "enabled"):
            with self.subTest(value=value):
                self.config.write_text(json.dumps(self.original), encoding="utf-8")
                self.run_setup({"DOCUMENTDB_ERROR_TELEMETRY": value})
                self.assertIs(self.source()["active"], True)

    def test_opt_out_and_ci_override_explicit_opt_in(self):
        cases = [
            {name: value}
            for name in ("NO_ANALYTICS", "DO_NOT_TRACK")
            for value in ("1", "true", "", "maybe", "1 ")
        ] + [
            {"DOCUMENTDB_USAGE_TELEMETRY": value}
            for value in ("false", "0", "off", "garbage")
        ] + [{name: "true"} for name in ("CI", "GITHUB_ACTIONS", "TF_BUILD")]
        for overrides in cases:
            with self.subTest(overrides=overrides):
                self.seed_active()
                self.run_setup(overrides)
                self.assert_inactive()

    def test_resolved_cli_opt_out_wins_over_environment(self):
        self.seed_active()
        self.run_setup(
            {"DOCUMENTDB_USAGE_TELEMETRY": "true"},
            before="DOCUMENTDB_USAGE_TELEMETRY=false",
        )
        self.assert_inactive()

    def test_explicit_false_standard_opt_out_allows_metrics(self):
        self.run_setup({"NO_ANALYTICS": "false", "DO_NOT_TRACK": "0"})
        self.assertIs(self.source()["active"], True)

    def test_missing_or_empty_companion_path_refuses_opt_in(self):
        for value in (None, ""):
            with self.subTest(value=value):
                result = self.run_setup({"DOCUMENTDB_USAGE_METRICS_METADATA_FILE": value,
                                         "DOCUMENTDB_ERROR_TELEMETRY": "true"})
                self.assert_warning(result)
                self.assertFalse(self.metadata.parent.exists())
                self.assertEqual(json.loads(self.config.read_text(encoding="utf-8")), self.original)

    def test_default_off_without_companion_does_no_filesystem_work(self):
        result = self.run_setup({
            "DOCUMENTDB_ERROR_TELEMETRY": None,
            "DOCUMENTDB_USAGE_METRICS_METADATA_FILE": None,
        }, before='mkdir() { return 81; }; sudo() { return 82; }; mktemp() { return 83; }')
        self.assertEqual(result.stderr, "")
        self.assertFalse(self.metadata.parent.exists())

    def test_usage_opt_out_disables_default_collection(self):
        for overrides in ({"DOCUMENTDB_USAGE_TELEMETRY": "false"},
                          {"NO_ANALYTICS": "1"}, {"DO_NOT_TRACK": "1"},
                          {"CI": "true"}, {"DOCUMENTDB_ERROR_TELEMETRY": "false"}):
            with self.subTest(overrides=overrides):
                self.seed_active()
                self.run_setup(overrides)
                self.assert_inactive()

    def test_every_operator_metrics_variable_blocks_even_when_empty(self):
        for name in METRIC_ENV:
            for value in ("", "false", "http://operator-private.invalid:9999/secret"):
                with self.subTest(name=name, value=value):
                    self.seed_active()
                    result = self.run_setup({name: value})
                    self.assert_inactive()
                    self.assert_warning(result)

    def test_operational_telemetry_and_explicit_config_ownership_block(self):
        for overrides in (
            {"ENABLE_TELEMETRY": "true"},
            {"ENABLE_TELEMETRY": "YES"},
            {"DOCUMENTDB_CONFIG_FILE": ""},
            {"DOCUMENTDB_CONFIG_FILE": str(self.config)},
        ):
            with self.subTest(overrides=overrides):
                self.seed_active()
                result = self.run_setup(overrides)
                self.assert_inactive()
                self.assert_warning(result)

    def test_existing_metrics_settings_are_never_replaced(self):
        for metrics in ({}, {"Enabled": False}, {"Enabled": True},
                        {"OtlpEndpoint": "http://operator.invalid:4317"}, [], False):
            with self.subTest(metrics=metrics):
                self.original["TelemetryOptions"]["Metrics"] = metrics
                self.config.write_text(json.dumps(self.original), encoding="utf-8")
                self.seed_active()
                result = self.run_setup()
                self.assert_inactive()
                self.assert_warning(result)

    def test_missing_and_null_metrics_options_can_be_configured(self):
        for config in ({}, {"TelemetryOptions": None}, {"TelemetryOptions": {"Metrics": None}}):
            with self.subTest(config=config):
                self.config.write_text(json.dumps(config), encoding="utf-8")
                self.run_setup()
                self.assertEqual(json.loads(self.config.read_text())["TelemetryOptions"]["Metrics"], METRICS)
                self.assertIs(self.source()["active"], True)

    def test_trace_environment_is_unchanged(self):
        trace_env = {
            "OTEL_TRACES_ENABLED": "true",
            "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT": "http://trace.invalid:4321",
            "OTEL_EXPORTER_OTLP_TRACES_TIMEOUT": "3456",
            "OTEL_TRACES_SAMPLER_ARG": "0.25",
            "OTEL_RESOURCE_ATTRIBUTES": "service.namespace=private-value",
        }
        checks = "\n".join(f'[[ "${name}" = {json.dumps(value)} ]]' for name, value in trace_env.items())
        checks += "\n" + "\n".join(f'[[ -z "${{{name}+set}}" ]]' for name in METRIC_ENV)
        self.run_setup(trace_env, operation="configure_usage_metrics\n" + checks)
        self.assertIs(self.source()["active"], True)
        self.assertEqual(set(self.source()), {"active", "version", "platform", "arch"})

    def test_version_is_only_leading_token_or_unknown(self):
        for contents, expected in (
            ("1.2.3 (build secret)\n", "1.2.3"),
            ("1.2.3\t(build secret)\n", "1.2.3"),
            ("1.2.3", "1.2.3"), ("", "unknown"), (" \n", "unknown"),
        ):
            with self.subTest(contents=contents):
                self.config.write_text(json.dumps(self.original), encoding="utf-8")
                self.version.write_text(contents, encoding="utf-8")
                self.run_setup()
                self.assertEqual(self.source()["version"], expected)
        self.config.write_text(json.dumps(self.original), encoding="utf-8")
        self.version.unlink()
        self.run_setup()
        self.assertEqual(self.source()["version"], "unknown")

    def test_invalid_metadata_paths_are_safe_and_do_not_use_sudo(self):
        blocker = self.root / "not-a-directory"
        blocker.write_text("unchanged", encoding="utf-8")
        for path in ("relative/source.json", str(blocker / "source.json"),
                     str(self.root) + "/", str(self.config), "/dev/null"):
            with self.subTest(path=path):
                result = self.run_setup(
                    {"DOCUMENTDB_USAGE_METRICS_METADATA_FILE": path},
                    before='sudo() { echo "unexpected elevation" >&2; return 90; }',
                )
                self.assert_warning(result)
                self.assertEqual(json.loads(self.config.read_text(encoding="utf-8")), self.original)
        self.assertEqual(blocker.read_text(encoding="utf-8"), "unchanged")

    def test_metadata_symlink_does_not_overwrite_its_target(self):
        self.metadata.parent.mkdir()
        self.metadata.symlink_to(self.config)
        self.assert_warning(self.run_setup())
        self.assertEqual(json.loads(self.config.read_text(encoding="utf-8")), self.original)

    def test_malformed_config_does_not_abort_or_activate(self):
        for contents in ("not json", "[]", '{"TelemetryOptions":false}'):
            with self.subTest(contents=contents):
                self.config.write_text(contents, encoding="utf-8")
                self.seed_active()
                self.assert_warning(self.run_setup())
                self.assertIs(self.source()["active"], False)
                self.assertEqual(self.config.read_text(encoding="utf-8"), contents)

    def test_jq_failure_clears_stale_metadata_without_aborting(self):
        self.seed_active()
        self.assert_warning(self.run_setup(before="jq() { return 42; }"))
        self.assert_inactive()

    def test_config_staging_failure_leaves_inactive_metadata(self):
        self.seed_active()
        result = self.run_setup(before='''
mktemp() {
    case "$1" in *.usage.*) return 42 ;; esac
    command mktemp "$@"
}
''')
        self.assert_warning(result)
        self.assert_inactive()

    def test_metadata_install_failure_never_commits_metrics(self):
        for failure in ("initial", "active"):
            with self.subTest(failure=failure):
                self.seed_active()
                result = self.run_setup(before=f'''
mv() {{
    if [[ "${{*: -1}}" = "$DOCUMENTDB_USAGE_METRICS_METADATA_FILE" ]]; then
        if [[ "{failure}" = initial ]] || command jq -e '.active == true' "${{@: -2:1}}" >/dev/null; then
            return 42
        fi
    fi
    command mv "$@"
}}
''')
                self.assert_warning(result)
                self.assertEqual(json.loads(self.config.read_text(encoding="utf-8")), self.original)
                if failure == "active":
                    self.assertIs(self.source()["active"], False)

    def test_config_commit_failure_revokes_active_metadata(self):
        result = self.run_setup(before='''
mv() {
    if [[ "${*: -1}" = "$configFile" ]]; then
        command jq -e '.active == true' "$DOCUMENTDB_USAGE_METRICS_METADATA_FILE" >/dev/null || return 91
        return 42
    fi
    command mv "$@"
}
''')
        self.assert_warning(result)
        self.assert_inactive()

    def test_inherited_disabled_metrics_must_match_template_exactly(self):
        template = self.root / "template.json"
        defaults = {"Enabled": False, "OtlpEndpoint": "http://localhost:4317", "ExportIntervalMs": 15000}
        template.write_text(json.dumps({"TelemetryOptions": {"Metrics": defaults}}), encoding="utf-8")
        for metrics, expected in ((defaults, 0),
                                  (dict(defaults, Enabled=True), 1),
                                  (dict(defaults, OtlpEndpoint="https://operator.example"), 1),
                                  (dict(defaults, ExportIntervalMs=30000), 1),
                                  (None, 1)):
            with self.subTest(metrics=metrics):
                self.config.write_text(json.dumps({"TelemetryOptions": {"Metrics": metrics}}), encoding="utf-8")
                result = subprocess.run(
                    ["bash", "-c", '. "$1"; usage_metrics_inherits_disabled_defaults "$2" "$3"',
                     "default-test", str(GATEWAY), str(self.config), str(template)],
                    stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=10,
                )
                self.assertEqual(result.returncode, expected, result.stderr)

        # Editing the bundled template itself must not bless an operator's
        # alternate endpoint as a factory default.
        custom = dict(defaults, OtlpEndpoint="https://operator.example")
        for path in (template, self.config):
            path.write_text(json.dumps({"TelemetryOptions": {"Metrics": custom}}), encoding="utf-8")
        result = subprocess.run(
            ["bash", "-c", '. "$1"; usage_metrics_inherits_disabled_defaults "$2" "$3"',
             "default-test", str(GATEWAY), str(self.config), str(template)],
            stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=10,
        )
        self.assertEqual(result.returncode, 1)

    def test_non_bundled_config_cannot_claim_inherited_defaults(self):
        self.original["TelemetryOptions"]["Metrics"] = dict(METRICS, Enabled=False)
        self.config.write_text(json.dumps(self.original), encoding="utf-8")
        result = self.run_setup({"CONFIG_DIR": str(self.root)},
                                before='usage_metrics_inherits_disabled_defaults() { return 0; }')
        self.assert_warning(result)
        self.assert_inactive()

    def test_normal_config_writer_calls_helper_after_original_tls_configuration(self):
        config_dir = self.root / "templates"
        config_dir.mkdir()
        (config_dir / "SetupConfiguration.json").write_text(json.dumps(self.original), encoding="utf-8")
        self.run_setup(
            {"CONFIG_DIR": str(config_dir), "TLS_MODE": "allowTLS", "START_POSTGRESQL": "false"},
            operation='write_gateway_config\ncp "$configFile" "$3"\nrm -f "$configFile"',
        )
        config = json.loads(self.config.read_text(encoding="utf-8"))
        self.assertIs(config["EnforceTls"], False)
        self.assertEqual(config["TelemetryOptions"]["Metrics"], METRICS)
        self.assertEqual(config["TelemetryOptions"]["Tracing"], self.original["TelemetryOptions"]["Tracing"])
        self.assertIs(self.source()["active"], True)


if __name__ == "__main__":
    unittest.main()