# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

subdir = src/test

check-regress:
	$(MAKE) -C regress all

check-extended-rum:
	$(MAKE) -C extended_rum_tests all

check-extended-rum-recovery:
	$(MAKE) -C extended_rum_recovery_tests all

check-recovery:
	$(MAKE) -C recovery_tests all
check-background-worker:
	$(MAKE) -C background_worker_tests all

check-perltests:
	$(MAKE) -C perltests check-perltests

installcheck:
	$(MAKE) -C regress installcheck

all: check-regress check-extended-rum check-extended-rum-recovery check-recovery check-background-worker check-perltests
