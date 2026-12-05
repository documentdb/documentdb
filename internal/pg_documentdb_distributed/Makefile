# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

EXTENSION = documentdb_distributed

# compilation configuration
MODULE_big = pg_$(EXTENSION)
EXTENSION_VERSION_HEADER = documentdb_distributed_extension_version.h

SQL_DEPDIR=.deps/sql
SQL_BUILDDIR=build/sql

template_sql_files = $(wildcard sql/*.sql)
generated_sql_files = $(patsubst %,build/%,$(template_sql_files))
DATA_built = $(generated_sql_files)
sql_file_inputs = $(wildcard sql/**/*.sql)
version_file_inputs = documentdb_distributed.control $(OSS_SRC_DIR)/scripts/generate_extension_version.sh

BUILD_SCRIPT_DIR = ../../
OSS_SRC_DIR = ../../
OSS_COMMON_SQL_HEADER = $(wildcard $(OSS_SRC_DIR)/common_header.sql)

# Prefixes
API_GUC_PREFIX=documentdb
API_GUC_PREFIX_V2=documentdb
EXTENSION_OBJECT_PREFIX=documentdb

# Schema Names
API_CATALOG_SCHEMA_NAME=documentdb_api_catalog
API_CATALOG_SCHEMA_NAME_V2=documentdb_api_catalog
API_DATA_SCHEMA_NAME=documentdb_data
API_DISTRIBUTED_SCHEMA_NAME=documentdb_api_distributed
API_SCHEMA_INTERNAL_NAME=documentdb_api_internal
API_SCHEMA_INTERNAL_NAME_V2=documentdb_api_internal
API_SCHEMA_NAME=documentdb_api
API_SCHEMA_NAME_V2=documentdb_api
CORE_SCHEMA_NAME=documentdb_core
CORE_SCHEMA_NAME_V2=documentdb_core
POSTGIS_SCHEMA_NAME=public

# Built-in roles
API_ADMIN_ROLE=documentdb_admin_role
API_BG_WORKER_ROLE=documentdb_bg_worker_role
API_READONLY_ROLE=documentdb_readonly_role

# TODO: Need to remove this with PG16 and expose only valid exports
ALLOW_DEFAULT_VISIBILITY=yes

include $(OSS_SRC_DIR)/Makefile.cflags

PG_CPPFLAGS += -I$(OSS_SRC_DIR)/pg_documentdb_core/include/ -I$(OSS_SRC_DIR)/pg_documentdb/include/

SOURCES = $(wildcard src/*.c) $(wildcard src/**/*.c)

OBJS = $(patsubst %.c,%.o,$(SOURCES))

DEBUG ?= no
ifeq ($(DEBUG),yes)
  PG_CPPFLAGS += -ggdb -O0 -g
  PG_CFLAGS += -ggdb -O0 -g
  override CFLAGS += -O0
  override CPPFLAGS += -O0
endif

SHLIB_LINK = $(libpq)

include $(OSS_SRC_DIR)/Makefile.global

clean-sql:
	rm -rf .deps/ build/

check:
	$(MAKE) -C src/test all

installcheck:
	$(MAKE) -C src/test installcheck

installcheck-minimal:
	$(MAKE) -C src/test installcheck-minimal $@

dist-install-check-minimal: installcheck-minimal

check-valgrind:
	$(OSS_SRC_DIR)/scripts/start_oss_server.sh -c -x -v -p 58070 -f $(CURDIR)/src/test/regress/regression_opts.conf
	@sleep 5
	DOCDB_ENABLE_VALGRIND=true $(MAKE) INSTALL_PG_PORT=58070 -C src/test installcheck || :
	$(OSS_SRC_DIR)/scripts/start_oss_server.sh -s -v

check-dist-minimal:
	$(MAKE) -C src/test $@

check-multinode-minimal:
	$(MAKE) -C src/test $@

check-multinode:
	$(MAKE) -C src/test $@

check-rbac-minimal:
	$(MAKE) -C src/test $@

check-rbac:
	$(MAKE) -C src/test check-rbac

citus-indent:
	citus_indent

analysis: citus-indent

check-regress:
	$(MAKE) -C src/test check-regress

# Before installing, trim any files extension*.sql files in the target install directory
install: trim_installed_data_files

trim_installed_data_files:
	rm -f $(DESTDIR)$(datadir)/$(datamoduledir)/$(EXTENSION)--*.sql

build-sql: $(generated_sql_files)

$(generated_sql_files): build/%: %
	@mkdir -p $(SQL_DEPDIR) $(SQL_BUILDDIR)
	@# -MF is used to store dependency files(.Po) in another directory for separation
	@# -MT is used to change the target of the rule emitted by dependency generation.
	@# -P is used to inhibit generation of linemarkers in the output from the preprocessor.
	@# -undef is used to not predefine any system-specific or GCC-specific macros.
	@# -imacros is used to specify a file that defines macros for the global context but its output is thrown away.
	@# `man cpp` for further information
	cpp -undef -w $(SQL_DEFINES) -imacros $(OSS_COMMON_SQL_HEADER) -P -MMD -MP -MF$(SQL_DEPDIR)/$(*F).Po -MT$@ $< > $@


include $(OSS_SRC_DIR)/Makefile.versions

src/documentdb_distributed_init.o: build/include/metadata/$(EXTENSION_VERSION_HEADER)