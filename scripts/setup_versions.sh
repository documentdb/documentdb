#!/bin/bash
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.


# fail if trying to reference a variable that is not set.
set -u
# exit immediately if a command exits with a non-zero status
set -e

# declare all the versions of dependencies
LIBBSON_VERSION=1.30.17

# This maps to REL_19_0:fd90c3221850d9ee1d05f4ce3f5420a54b3e471c
#TODO(PG19): Move this to a release version.
POSTGRES_19_REF="REL_19_STABLE"

# This maps to REL_18_7:f5c41f6681c910b3f69951bf6fb97c6d74605d25
POSTGRES_18_REF="REL_18_7"

# This maps to REL_17_12:702b3dc86d35bcc08c8e23cffa3c4d9fe9d32c85
POSTGRES_17_REF="REL_17_12"

# This maps to REL_16_16:c0534eb02de050ac1035ad7b3ad7c3f02980f153
POSTGRES_16_REF="REL_16_16"

# This maps to REL_15_20:6a84c5137e820f46f0123276f546eec5b9a56e70
POSTGRES_15_REF="REL_15_20"

# This contains the fix for supporting extended stats on expressions.
CITUS_12_VERSION=cf0e6c359c07a0273e3946fadaed170e77fa5eea
# Citus v14.2.0.
CITUS_14_2_VERSION=58702e722c6efbae45e3cade885b476e4fddc7e1
# Citus v14.3.0.
CITUS_14_3_VERSION=b960093dd67db2634778a807b414cab1cde2ffe2
# This contains the PostgreSQL 18 orphan-cleanup snapshot fix.
# ISSUE-TODO-CRITICAL-dmmelnik-2026/09/18: Update CITUS_14_VERSION to the official 14.3 release and drop 18 specific citus line
# PG18 special version is required until we have a fix for https://github.com/citusdata/citus/pull/8676 (Keep orphan cleanup snapshot active on PostgreSQL 18)
CITUS_14_PG18_VERSION=5c292aaf0eda3c5e1744d6f47390cf11bffb978d

# This is commit d66640112d88572d21dc93ff873cafe3b11c9521
RUM_VERSION=1.3.15
# This is commit 5cedfa472ccc83567aa23ec645925ed8489a7797
PG_CRON_VERSION=v1.6.8

#TODO(PG19): Move this to a stable version.
PG_CRON_PG19_VERSION=16618e69cb38f69abd6512b90e8c742010582e0e

# This is commit f37c13f68b57d2c3472b2214fbcff699d6d34876
PGVECTOR_VERSION=v0.8.7

# This is commit 8ee86c96f0fd72390f890aa8a336fda6d3ab4c6c
PGVECTOR_PG19_VERSION=v0.8.6

#TODO(PG19): Move this to a stable version.
POSTGIS_PG19_VERSION=3.7.0beta1
POSTGIS_VERSION=3.6.5
INTEL_DECIMAL_MATH_LIB_VERSION=applied/2.0u3-1
PCRE2_VERSION=10.50
UNCRUSTIFY_VERSION=uncrustify-0.68.1

function GetPostgresSourceRef()
{
  local pgVersion=$1
  if [ "$pgVersion" == "19" ]; then
    echo $POSTGRES_19_REF
  elif [ "$pgVersion" == "18" ]; then
    echo $POSTGRES_18_REF
  elif [ "$pgVersion" == "17" ]; then
    echo $POSTGRES_17_REF
  elif [ "$pgVersion" == "16" ]; then
    echo $POSTGRES_16_REF
  elif [ "$pgVersion" == "15" ]; then
    echo $POSTGRES_15_REF
  else
    echo "Invalid PG Version specified $pgVersion";
    exit 1;
  fi
}

function GetCitusVersion()
{
  local citusVersion=$1
  if [ "$PGVERSION" == "18" ]; then
    echo $CITUS_14_PG18_VERSION
  elif [ "$citusVersion" == "14.3" ] || [ "$citusVersion" == "v14.3" ] || [ "$citusVersion" == "$CITUS_14_3_VERSION" ]; then
    echo $CITUS_14_3_VERSION
  elif [ "$PGVERSION" == "17" ]; then
    echo $CITUS_14_2_VERSION
  # 14 and v14.0 are legacy aliases that resolve to the 14.2 line.
  elif [ "$citusVersion" == "14.2" ] || [ "$citusVersion" == "v14.2" ] || [ "$citusVersion" == "14" ] || [ "$citusVersion" == "v14.0" ] || [ "$citusVersion" == "$CITUS_14_2_VERSION"  ]; then
    echo $CITUS_14_2_VERSION
  # allow the caller to specify the version as 12 or v12.1 or v12.1.6 or v12.1.14
  elif [ "$citusVersion" == "12" ] || [ "$citusVersion" == "v12.1" ] || [ "$citusVersion" == "$CITUS_12_VERSION" ]; then
    echo $CITUS_12_VERSION
  else
    echo "Invalid Citus version specified $citusVersion. Please use $CITUS_12_VERSION, $CITUS_14_2_VERSION, or $CITUS_14_3_VERSION."
    exit 1  
  fi
}

function GetRumVersion()
{
  echo $RUM_VERSION
}

function GetLibbsonVersion()
{
  echo $LIBBSON_VERSION
}

function GetPgCronVersion()
{
  if [ "$PGVERSION" == "19" ]; then
    echo $PG_CRON_PG19_VERSION
  else
    echo $PG_CRON_VERSION
  fi
}

function GetPgVectorVersion()
{
  if [ "$PGVERSION" == "19" ]; then
    echo $PGVECTOR_PG19_VERSION
  else
    echo $PGVECTOR_VERSION
  fi
}

function GetIntelDecimalMathLibVersion()
{
  echo $INTEL_DECIMAL_MATH_LIB_VERSION
}

function GetPcre2Version()
{
  echo $PCRE2_VERSION
}

function GetPostgisVersion()
{
  if [ "$PGVERSION" == "19" ]; then
    echo $POSTGIS_PG19_VERSION
  else
    echo $POSTGIS_VERSION
  fi
}

function GetUncrustifyVersion()
{
  echo $UNCRUSTIFY_VERSION
}