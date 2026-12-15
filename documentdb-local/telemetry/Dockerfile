# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

# Build context: oss/documentdb-local. Isolated collector runtime and tests.
FROM python:3.13-slim-trixie AS runtime
ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY telemetry/requirements.txt ./requirements.txt
ARG PYTHON_PACKAGE_INDEX=https://pypi.org/simple
RUN pip install --no-cache-dir --index-url "$PYTHON_PACKAGE_INDEX" \
    --requirement requirements.txt && pip check
COPY telemetry/aggregation.py telemetry/receiver.py ./
COPY PRIVACY.md ./PRIVACY.md
USER 10001:10001
ENTRYPOINT ["python3", "/app/receiver.py"]

# The CLI is test-only; production never has access to a container engine.
FROM docker:29-cli AS test-cli

# Optional test image also exercises the real startup helper with Bash and jq.
FROM runtime AS test
USER root
RUN apt-get update && apt-get install -y --no-install-recommends bash jq \
    && rm -rf /var/lib/apt/lists/*
COPY --from=test-cli /usr/local/bin/docker /usr/local/bin/docker
COPY telemetry/ ./telemetry/
COPY scripts/ ./scripts/
COPY examples/ ./examples/
USER 10001:10001
RUN python3 -m unittest discover -s telemetry/tests -v \
    && python3 -m unittest discover -s scripts/documentdb_local_tests -p test_otel_usage_configuration.py -v
ENTRYPOINT ["python3", "-m", "unittest", "discover", "-s", "telemetry/tests", "-v"]