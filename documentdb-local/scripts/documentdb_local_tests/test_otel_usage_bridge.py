# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Run companion coverage through the existing local-image test discovery.

CI must build the isolated companion test target; a missing Docker engine is
an error there, not a successful skip. Local source-only runs can still run
the standard-library aggregation tests without Docker or OTLP dependencies.
"""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest
import uuid


LOCAL_ROOT = Path(__file__).resolve().parents[2]


class UsageBridgeDiscoveryTests(unittest.TestCase):
    def test_aggregation_through_existing_discovery(self):
        result = subprocess.run(
            [sys.executable, "-m", "unittest", "discover", "-s",
             str(LOCAL_ROOT / "telemetry/tests"), "-p", "test_aggregation.py"],
            stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK", result.stderr)

    def test_companion_image_through_existing_discovery(self):
        ci = any(os.environ.get(key) for key in ("CI", "GITHUB_ACTIONS", "TF_BUILD"))
        docker = shutil.which("docker")
        if docker is None:
            if ci:
                self.fail("CI requires Docker for the companion test target")
            self.skipTest("Docker is unavailable in this local source-only environment")
        probe = subprocess.run(
            [docker, "info", "--format", "{{.ServerVersion}}"],
            stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30,
        )
        if probe.returncode != 0:
            if ci:
                self.fail("CI requires a running Docker engine for companion tests")
            self.skipTest("A Docker engine is unavailable in this local environment")

        tag = "documentdb-usage-ci:" + uuid.uuid4().hex
        command = [docker, "build", "--target", "test", "--tag", tag,
                   "--file", str(LOCAL_ROOT / "telemetry/Dockerfile")]
        # Optional trusted public mirror for environments that cannot reach
        # the default package host. TLS verification is never disabled.
        index = os.environ.get("DOCUMENTDB_USAGE_TEST_PACKAGE_INDEX")
        if index:
            command.extend(["--build-arg", "PYTHON_PACKAGE_INDEX=" + index])
        command.append(str(LOCAL_ROOT))
        try:
            result = subprocess.run(
                command, stdin=subprocess.DEVNULL, capture_output=True,
                text=True, timeout=600,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        finally:
            # Delete only the unique image created by this invocation.
            subprocess.run(
                [docker, "image", "rm", "--force", tag],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, timeout=30, check=False,
            )